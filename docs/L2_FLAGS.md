# The L2 replay flags

*Part of the reference tier. The map of the documents is [`MAP.md`](MAP.md). How to run one is
[the guide's part 1](using/03-l2-replay/01-the-run-and-its-inputs.md).*

`l2_replay` takes six positional arguments and then flags:

```text
toy_quant l2_replay <trades_csv[.gz]> <depth_or_incremental_csv> <symbol> [ms_delay] [strategy] [quantity_scale] [queue_model]
```

The binary prints this page's spine itself -- `toy_quant --help` -- grouped the same way, and `lint_prose.py` fails the
build if a flag exists in the parser and in no document, so the two cannot drift apart. What follows adds the part a
one-line usage text cannot carry: which flags change what a run *prints*, and the two or three caveats each has.

## Strategy names

The active L2 line is one class under several signal configs, which is why the names outnumber the classes. The L1 names
are frozen: they exist so recorded results stay reproducible, and new work belongs to the L2 line. They are **not built by default**: configure `-DBUILD_LEGACY_L1=ON` to compile them; the default build accepts the names and refuses each with "the legacy L1 line is not built".

| name | what it is |
|---|---|
| `passive_l2` | depth-aware reference baseline (`l2_baseline` is the same config) |
| `l2_depth`, `l2_micro`, `l2_flow` | the same class with one signal isolated: depth, micro-price, or trade flow |
| `flow_aware_l2` | flow and depth together |
| `inventory_aware_l2` | the same root with the inventory shift in the quote |
| `active_l2` | the mainline: depth, micro-price, flow, inventory limits, toxicity and weak-flow guards, volatility adaptation |
| `adaptive_l2` | compatibility alias for `active_l2` |
| `trend_l2` | the non-market-making line: an EWMA cross sets a target position, clips at the touch build it, and a stop, a time stop or the exit band closes it |
| `execution_l2` | the execution line: works one parent order, takes no view on direction, reports `[EXECUTION_ALGO]` |
| `optimized`, `naive` | the touch-only baselines; neither implements the L2 entry point, so neither sees depth |
| `l1`, `passive_l1`, `inventory_aware_l1`, `flow_aware_l1`, `active_l1` | the frozen L1 line; `l1` is the complete replay-oriented one and the others are its reference baselines |

## Sizing, and the trap under it

`--order-size` and `--inventory-limit` override what the instrument derives: `order_size = quantity_scale/1000` and
`inventory_limit = quantity_scale/10`. That derivation assumes quantities are fractional, and `BTC-PERPETUAL` declares
`quantity_scale = 1` because its quantity is already a contract count -- so without the two flags a perpetual run quotes
one contract and holds at most one, every PnL is a few cents and the inventory logic is unreachable. A run that wants to
watch a position build names both: `--order-size=10 --inventory-limit=100`.


## The flags, by what they change

<!-- The table below is inlined into `using/01-getting-started.md`, so it carries no relative links: a link inside an
     included snippet resolves against the page that includes it, and `using/06-...` became `using/using/06-...` and
     aborted `mkdocs --strict` the first time the fold was parsed as Markdown. Anything that needs a link lives in the
     prose below the table, which stays on this page. -->
<!-- --8<-- [start:flags] -->
| purpose | flags | what to know |
|---|---|---|
| which data | the six positional arguments, `--fast-validation` | `--fast-validation` skips the per-event checks a replay of known-good files does not need, and is what every recorded run uses |
| quiet | `--no-output` | suppresses the per-event lines, not the summary |
| calibration | `--calib=auto\|off\|require` (default auto), `--calib-config=PATH`, `--calib-hash=SHA256` | the read-only calibration oracle: auto loads `config/calib/<symbol>.json` when present and disables with a named reason when absent; require makes a missing config a startup error; off never loads; `--calib-hash` asserts the config file's sha256 against the deploy manifest; the oracle logs `[CALIB] ...` and never touches the order path |
| the reference price | `--signal-mode=baseline\|depth\|micro\|flow\|depth_noguard`, `--wall-gate-ms=N`, `--wall-gate-binary=on\|off`, `--wall-gate-norm=raw\|credible`, `--single-sided-enter=W`, `--single-sided-exit=W2`, `--hawkes-tau-ms=T`, `--hawkes-ratio=R`, `--hawkes-move-bps=M`, `--hawkes-hold-ms=H`, `--log-fair-ref` | which mid the maker centres its quotes on: the plain mid (`baseline`), the depth-imbalance-shifted mid (`depth`), the size-weighted microprice (`micro`), or the production Flow reference (`flow`, the microprice plus the depth and trade shifts). The default is `flow`, so every recorded run reproduces. `depth_noguard` is the depth head with the flow guards off (the forward candidate's mode, registered 2026-12-06); the replay pair `--signal-mode=depth --flow-guard=off` is the same arm. **Measured 2026-12-06** on the cal-49 sample over the two windows (09:00-12:00 and 12:30-15:30 UTC) with the base configuration held fixed: the depth mode improved the flow head by **+52.5 %** (the paired day-level mean positive, t = +1.84, the leave-one-out mean on the same sign, the family DSR 1.000), and the flow mode was statistically indistinguishable from the plain mid -- the depth-imbalance shift is the component that pays, not the microprice or the trade shift. Both windows carried a positive difference (09:00-12:00 +23 %, 12:30-15:30 +110 %), but the morning window alone sits inside the noise (t = +1.07): the figure is a calibration-sample result, not a live claim. `--depth-levels=N` (default 5) sets how many book levels the depth imbalance sums, and `--depth-shift-bps=D` replaces the fixed two-tick depth shift with D basis points of the reference price (0 keeps the ticks, so every recorded run reproduces); it is a profile-carried live key (`engine.depth_shift_bps`, OWNER_ONLY) since the 2026-12-26 UP c2 tick audit, because the default two ticks are 50.96 bps at a 0.03925 mid on 0.0001 but only 5.1 bps on 0.00001, and the live UP c2 `depth_noguard` signal rides that shift. `--wall-gate-ms=N` makes the depth reference count a book level only after it has stood for N ms -- the age-weighted credible depth -- and `--wall-gate-binary=on|off` zeroes a young level instead of weighting it by its age (`on` is the binary form, `off` the smooth ramp); 0/off is every recorded run. `--wall-gate-norm=raw|credible` (default `credible`) normalises the gated imbalance by the raw depth sum instead of the credible one, so the gate can only damp the imbalance and never flip it across the mid (the churn fix's arm, 2026-12-07). `--single-sided-enter=W`/`--single-sided-exit=W2` expose the strategy's single-sided flow bias to a replay arm: when the recent trade imbalance reaches W one-sided, the side the flow would hit is not quoted, and it resumes below W2 (the hysteresis band; both 0 leave every recorded run unchanged). The bias is the Hawkes line's layer-2 first arm (2026-12-07: the branching ratio 0.402, the high-state jump hazard lift +0.186, the current cooldown intercepts 46.1 % of the jump's immediate volume). `--hawkes-tau-ms=T`/`--hawkes-ratio=R` are the line's designed object: a per-side taker intensity decaying with time constant T, and the side the flow is hitting (its share above R) pulled. Both 0 leave every recorded run unchanged. `--hawkes-move-bps=M` conditions the pull on the 1 s mid return already exceeding M bps (the conditional variant registered after the unconditional arm's cal loss). `--hawkes-hold-ms=H` (default 0) is the action-shape fix's arm: on the crossing print the pulled side is cancelled and re-quoted after H ms, instead of zeroed on every view until the intensity decays -- the audit measured the recorded arm's pull live 87 % of the clock and its first wave still taken (2026-12-07). This is the wall-persistence gate's engine form (2026-12-07): the offline separation between the high-wall_fade fills and the rest is -8.8 to -11.0 bps of 5 s markout, day-clustered t -4.0 to -5.2, with the strategy's reference swapped to the credible imbalance and nothing else changed. `--log-fair-ref` (log-only, default off) appends the reference the quote target arithmetic actually read to each `[I1]` line as three fields: `fair_ref` (price, the mid displaced by the selected signal -- for `depth`/`depth_noguard`, `mid + depth_imbalance x 2 ticks`), `fair_shift_ticks` (venue ticks, `(fair_ref - price)/tick_size`, signed) and `fair_imb` (dimensionless signed `(bid_depth - ask_depth)/(bid_depth + ask_depth)` over the configured `--depth-levels`, or the wall gate's credible imbalance when `--wall-gate-ms>0`); the recorded `price` stays the mid, nothing in the strategy, matcher or accounting reads the fields, and with the flag off every `[I1]` line is byte-identical. The fields ride the `[I1]` lines, so they need an I1 policy flag (the Phase-0 row) and are absent from a run that prints no `[I1]`; the live profiles do not set it |
| the flow guards | `--flow-guard=on\|off`, `--trade-window=N`, `--toxicity-flow-threshold=X` | the trade-flow guards on `active_l2`: the switch, the number of recent prints the imbalance reads, and the one-sided share that pauses the against-flow side. The defaults are on / 16 / 0.65, the set every recorded run used; naming them makes the guard a testable arm without moving the baseline |
| the imbalance guard | `--obi-cancel-threshold=X` | the top-1 touch-imbalance guard (replay-only; the live-key schema does not carry it): when the touch's `(bid_size - ask_size) / (bid_size + ask_size)` is at or above `X` (0 = off; `0<X<=1`), the at-risk side is cancelled and withheld -- `imb >= X` the ask (a bid-heavy touch is an ask a buyer would lift), `imb <= -X` the bid -- for the whole side, adding and reducing quotes alike, with no hysteresis or cooldown. It is the cancel form of the touch imbalance the `--obi-adverse-threshold`/`--obi-adverse-ticks` hysteresis only widens on: a resting at-risk order is pulled on the view the signal fires by the side-specific cancel the directional shield uses, so the safe side keeps its queue position and the queue-hold rule does not hold it; new quotes on that side are withheld while the signal holds, and the side is eligible again and returns at its next normal refresh once the signal clears (no release-time refresh; a cancelled side re-enters the way a filled side does). `0` leaves every recorded run bit-identical; `--obi-cancel-threshold=0.70` is the registered 15m guard arm. |
| quoting | `--base-spread-ticks`, `--refresh-price-ticks`, `--refresh-price-bps`, `--inventory-shift-ticks`, `--edge-cover-ticks`, `--min-spread-ticks` | `0` leaves each at the strategy's own setting; `--base-spread-ticks=1` quotes at the touch. `--advance-debounce-ms=D` holds back only the side that would move towards the market, for D ms after the fair price last moved, while the side that retreats goes out at once -- measured at 10 ms it turned a -4.61 bps closed median into +12.40 on 6 of 7 days and halved the fills, and at 80 ms it changed nothing. `--close-side-ticks=N` brings the side that *reduces* the position in to N ticks while it is not flat, and at 10 ms with the debounce it read +11.41 on 4 of 7 days against the debounce's +12.40 on 6: it trades capture for turnover and does not pay here. `--extra-layers=L` quotes L further passive layers one tick behind the first, and at 10 ms with one contract it lifted the fills from 17 to 26 a window and the closed median from +12.40 to **+26.18** on 5 of 7 days *(recorded; the re-derivation reads **+9.83**, and the recorded value is archived 2026-11-26 as unreachable -- the layer buys fills and gives up capture)* -- the inventory goes from 3-9 contracts to 4-10, so it is a sized decision rather than a free one. `--jump-window-ms`/`--jump-ticks`/`--jump-cooldown-ms` pull the quotes when the mid crosses `--jump-ticks` inside the window and hold them off for the cooldown; at 10 ms that fires often enough that the fills fall to 0-1 a window, which is why all of these default to off. The first version of this table explained it as "two ticks in 40 ms is normal on a half-basis-point tick", which was 10x low on the tick (5.2 bps here) and is not the mechanism; the measurement is the fills, the cause is not established. `--jump-bps=B` is the same trigger in basis points of the current mid (one setting then means the same on every instrument; the parser refuses naming both rulers), `--jump-bps-per-tick=K` is the tick-scaled ruler the UP seat runs from the 2026-12-22 00:00Z release: the threshold on each view is `max(20, K * tick_bps)` bps with `tick_bps = tick_size / mid * 1e4` and the 20 bps floor the named constant `ActiveL2MarketMakerConfig::kJumpFloorBps`, so K is a multiple of the tick and the floor keeps a small-tick instrument off ordinary noise; a non-positive mid or tick has no ruler and cannot arm a jump, the parser refuses naming it with `--jump-bps` or `--jump-ticks` (one trigger names one ruler), and `jump_range_active()` (the amend's toxicity switch) and the pause trigger compare the same threshold on the same view's mid. The UP evidence: at a 0.035 mid a 0.0001 tick is ~28.6 bps, so the fixed 12 bps ruler was 0.42 tick and the 2026-12-21 00:31Z read was jump-dominant (`jump_pauses=509` against `advance_skips=1`), which is why the owner's 2026-12-21 decision moved UP to the formula with K=1.5 provisional pending the k in {1.25, 1.5, 2.0} sensitivity; and `--jump-directional` freezes only the side the sweep hit -- a downward jump pulls the bid and an upward one the ask, each with its own clock, so the other side keeps quoting to catch the post-sweep refill (the 2026-12-06 12-03 ablation: base -4.62 USD, undirected cooldown -0.77, directional -2.32, fills 179/160/154). `--jump-safe-reprice` is the directional shield's companion arm: on the view that *arms* the freeze it asks the next quote build to replace both resting sides, so the un-hit side leaves its pre-jump price for the current fair instead of the queue-held stale quote (off by default; measured 2026-12-10 on UP's 23 IS days it moves the fills 961 -> 967 against the symmetric 1157, so the stale safe side is **not** the directional arm's fill loss; its one gain is the worst day, -14.69 -> -12.77, and it stays off). `--obi-adverse-threshold=X`/`--obi-adverse-ticks=T` place the thin side's new quote T ticks further from the mid when the touch's depth imbalance `|bid_size-ask_size|/(bid_size+ask_size)` is at or above X (0 = off; T=0 suppresses the depth shift instead of widening); it acts at quote placement only and is never a cancel trigger (the measured lesson: a microstructure signal used as a cancel trigger buys churn). `--ml-toxicity-quantile=<0|1|2|5>` arms the frozen ML toxicity gate: the cal-fitted GBDT-B's probability over the cal top 1%/2%/5% threshold (a static scalar from the cal fit, never a sliding quantile) retreats that side `--ml-toxicity-ticks=N` (default 2) ticks for `--ml-toxicity-ttl-ms=T` (default 300) -- the #4's own action, with the two detectors' latches unioned so a double trigger still retreats once; `--ml-toxicity-per-view` evaluates the gate at every view instead of the training grid's 100 ms (the S0 cadence arm, model and thresholds unchanged); `--ml-toxicity-inventory-frac=F` arms the S1 asymmetry -- beyond F of the inventory cap the gate retreats only the exposure-increasing side, the reducing side only on the top 0.5% score; `--ml-toxicity-model=<1|2>` picks the frozen scorer (1 the M2 GBDT-B, 2 the S2 cost-weighted refit, its own static thresholds); `--ml-toxicity-band=<lo>:<hi>` (with `--ml-toxicity-extreme-taker=F`) arms the S3 conditional vote -- the model fires only inside that 500 ms depth-drop band, and below it only on the top-0.5% score with the taker flow extreme; `--dump-ml-features=PREFIX` (replay-only) writes one CSV row per `--dump-ml-every=N` views (default 1) of the 17-dim feature assembly the gate reads, with the mid, the tick bps and the #4 latches -- the ML v2 panel's rows, which are the engine's own numbers rather than a Python re-derivation; replay-only until the screening passes (no live key). `--volume-skew=<percent>:<scale>,...` scales the *adding* side's new quotes by the band the carried position has crossed (percent of `--inventory-limit`), while the quote prices and the closing side keep their size -- the large-tick literature's volume-control lever, where a price skew is unaffordable at an 8 bps tick; empty is off (the arm's engine cut, CLI-only; measured 2026-12-10 on the UP 23 IS days it improves the inventory path by +0.96 USD/day but loses 1.98 of capture, so no live key). `--inventory-shift-ticks` is the legacy `inventory_aware_l2` quote shift: it is accepted only with that strategy and refused on `active_l2`/`adaptive_l2`, where it was silently ignored (D3, 2026-12-21); it is **deprecated** in the registry (`okx_status: deprecated`) -- no legal profile carries it, `--set` refuses it, and the mechanism stays compiled for the legacy strategy only. **2026-12-26 UP c2 tick audit:** `--refresh-price-bps=D` is the same refresh threshold as `--refresh-price-ticks` in basis points of the last quoted fair price (one ruler in two units; the parser refuses naming both), and the bps A ruler's min-2-tick floor is why the live `quote_distance_bps: 15` profile actually quoted 2 ticks = about 51 bps at a 0.03925 mid on the 0.0001 tick, while the same setting is about 15 bps on 0.00001. |
| the ML toxicity v2 model | `--ml-toxicity-flat-model=PATH` | the replay-only external loader for the v2 walk-forward: at startup it reads the binary bundle `PATH` (the self-test's is `tests/fixtures/ml_toxicity_flat_bundle.bin`, written by the v2 exporter) into flat fixed-length arrays -- every fold's trees and its half-open `[start_ms, end_ms)` window, the fold's per-instrument frozen tau_i, and the symbol table -- so a retrain is a bundle swap and not a C++ rebuild; scoring walks the arrays by integer index and allocates nothing, and a corrupt bundle is a startup error naming the file and the offending field. Replay-only until the v2 screening passes (no live key); the v1 frozen model and its flags are unchanged |
| quote geometry | `--quote-distance-bps`, `--venue-tick-size=T`, `--venue-tick-ack`, `--onesided-inventory-frac`, `--layer-gate-pos-frac`, `--aging-add-stop-s`, `--aging-add-stop-mode=hard|soft`, `--aging-walk-s`, `--aging-taker-s`, `--aging-taker-slice-ct`, `--clip-taper-p`, `--state-taker-u-safe`, `--state-taker-t`, `--state-taker-slice-frac`, `--state-taker-walk-ticks`, `--state-taker-passive-ticks`, `--state-taker-rv-mult`, `--state-taker-move-ticks`, `--state-taker-move-window-s`, `--layer-frac`, `--layer-step-bps`, `--taker-fee-bps`, `--high-price-short-cap=PRICE:FRAC`, `--high-price-short-cap-dwell-ms=N`, `--throttle-adverse-bps`, `--throttle-units`, `--close-floor-ticks`, `--close-floor-frac`, `--exit-size-frac`, `--exit-state-ticks`, `--exit-state-frac`, `--entry-widen-ticks`, `--entry-widen-frac`, `--state-routed-exit`, `--state-routed-no-taker` | `--quote-distance-bps=D` sets the half width in basis points of the reference price and the strategy turns it into `max(min_ticks, round(D / tick_bps))` ticks of the effective tick, one tick being worth `tick / price` -- the same economic distance on every instrument and tick regime, where a fixed tick count is 3 ticks (16 bps) on UP at the old 0.0001 tick and 3 ticks (22 bps) on DNA. `min_ticks` is 2 for every recorded run (the recorded `max(2, ...)` rule, which kept a coarse-tick quote off the touch) and 1 when an explicit effective venue tick is named. It and `--base-spread-ticks` set one distance in two units and are refused together. **Effective venue tick (replay-only, 2026-12-25):** `--venue-tick-size=T` sets the one tick the book, matcher, validators and quote grid all use (the resolved `InstrumentSpec.tick_size`), so a venue's `tickSz` change -- OKX UP/NES moved 0.0001 to 0.00001 on 2026-12-25 -- is replayed without editing the compiled specification; a `T` differing from the compiled tick is refused unless `--venue-tick-ack` acknowledges it, and the acknowledged run logs a `[TICK] WARNING` naming both ticks. With the explicit tick the bps floor drops from 2 ticks to 1 and the grid snaps take a 1e-9-tick tolerance, so a price already on a fine grid does not land one tick out in binary (`0.0399 / 0.0001 = 398.999...`); a run naming neither flag is bit-identical to the recorded geometry. **Profile pattern:** a venue-tick change needs no profile edit when the profile already quotes in bps (`quote_distance_bps` / `--quote-distance-bps`, as UP `up_v2_c2` does at 15 bps: 2 ticks at 0.0001 and 6 ticks at 0.00001 around 0.042), whereas a profile quoting in `base_spread_ticks` / `delta0_spread` states a tick-count intent and must be re-chosen when the tick moves (NES `base_spread_ticks: 3` / `delta0_spread: true`), because the same 3 ticks is 3x the bps distance on a 10x finer tick. The replay-only flags are absent from the live-key schema and refused on `ws` and on a two-book replay. `--onesided-inventory-frac=F` stops the adding side at F of the inventory cap, so the position is worked down by the closing side alone; the cap is the same rule at 1.0 and F acts earlier. The inventory-conditional layer gate (`--layer-gate-pos-frac=F`, replay-only, 0 = off) takes the same fraction but removes only the **adding side's extra layers** once `|position|/inventory_limit >= F`, keeping the primary quote and the whole closing side (with `--extra-layers=1` the working quote goes from 1+1 layers to 1 on the adding side); it gates on the raw ratio, not on the skew comfort, and is refused outside `l2_replay`/`ws`. The **inventory-aging phases** (`--aging-add-stop-s` and `--aging-add-stop-mode=hard|soft` are live keys since `ops/up-live-usd-cap`; `--aging-walk-s`, `--aging-taker-s`, `--aging-taker-slice-ct` remain replay-only; all default off) read one clock — the seconds since the last reduction while a position is carried, or since it opened when no reduction has happened — and escalate on it: at T1 the adding side goes silent (`--aging-add-stop-mode=hard|soft`, a live key since `ops/up-live-usd-cap`, default `hard` = that silence; `soft` replaces the age>=S silence with the A1 v3.1 taper `m = clamp((1-u)^P, m_floor, 1)` on the adding side, with `u = |position|/L0_eff` — the normalized `u = |q|*P*ctVal/(K*N0)` under `--usd-cap-k` — `P = --clip-taper-p`, `m_floor = min_order_quantity/base_clip` enforced by the existing min-lot clamp, `m = 1` at age<S, no silence, closing side full; `soft` needs `--aging-add-stop-s=S>0` and `--clip-taper-p=P>0`, an unknown mode is refused by name, and absent/`hard` is bit-identical to the pre-existing behaviour); at T2 the closing side walks in by `--hold-skew-ticks` (the hold-timer's walk); at T3 the closing side is worked by reduce-only IOC taker slices at the touch of at most `--aging-taker-slice-ct` contracts (`0` = the whole room per slice), one slice in flight at a time, with resting closing quotes pulled; the T3 phase latches until flat (a slice is itself a reduction and would otherwise reset the clock), then the plain two-sided quote resumes. The taker fills are priced by the matcher at the venue's taker fee (`--taker-fee-bps=R` overrides the instrument's taker rate for a sensitivity run, 0 = the venue's own: UP 5 bps; the pre-existing `--maker-fee-rate` is the maker analogue), and `flatten_orders`/`flatten_quantity` count the slices. Both default to off, so every recorded number stands; the 2026-12-20 pre-registered reads (`okx-up-gating-2026-12-20.md`, `okx-up-aging-2026-12-20.md`) are their first arms. The **attack/defence offline re-design arms** (protocol `okx-up-attack-offline-protocol-2026-12-20.md`; default off) are: **`--clip-taper-p=P`** (M2a; a live key since `ops/up-live-usd-cap` as `engine.clip_taper_p`; M3/M4 remain replay-only and refused outside `l2_replay`/`ws`) — the adding side's clip is multiplied by `(1-|position|/L0)^P` while the closing side stays at 100% and the room/share clamps are unchanged (the result is floored to the lot and raised to the minimum, never above Base); **`--state-taker-u-safe=F`** with `--state-taker-t=S --state-taker-slice-frac=F --state-taker-walk-ticks=N --state-taker-passive-ticks=N --state-taker-rv-mult=X --state-taker-move-ticks=N --state-taker-move-window-s=S` (M3) — a market-state-conditional exit: the state is active when the trailing-15-min `rv15` is at least `rv-mult × 27.5` bps/√min, or the existing #4 retreat/`protective_retreat_active()` holds, or the mid moved at least `move-ticks` ticks over `move-window-s`; it latches when `|position|/L0 ≥ u-safe` and the state is active, silences the adding side, walks the closing side in by `passive-ticks` while latched, then after `t` seconds sends reduce-only IOC slices of `min(room, round(slice-frac·L0))` at `touch ∓ walk-ticks` ticks (the matcher walks the displayed L2 ladder and charges the 5 bps taker fee; the slip is in the record and reported); the latch resets on flat or when the state clears; **`--layer-frac=F`** (M4) — Base's per-side total `T = 2·q_base` is split into `L1 = clamp(round(F·T), 1, T-1)` at the primary price and `L2 = T−L1` at the layer-1 price (`T=1` → L1=1/L2=0; `F=0.50` reproduces Base exactly; needs `--extra-layers ≥ 1` and cannot combine with `--max-depth-ratio`/`--layer-step-bps`). The 2026-12-20 offline protocol is their first use; no recorded number moves while they are off. `--high-price-short-cap=PRICE:FRAC` is the replay-only B1 arm for a binary book in its high-probability tail: while the reference price is strictly above `PRICE`, the sell side may not take the position below `-FRAC` of the inventory limit -- the sell size is clipped to the room above the cap (or the side is suppressed when that room is below the venue minimum, never rounded up past the cap), the buy side and the long-reducing sells keep their size, and below or at `PRICE` the rule is off. The flag is one `price:frac` pair on the l2_replay/ws family (e.g. `0.55:0.25`), absent on the live-key schema, and leaves every recorded run unchanged when not named. `--high-price-short-cap-dwell-ms=N` is the B2 replay-only gate of the same cap: the cap turns on only after the reference price has been strictly above `PRICE` at every observed view for at least N ms -- the timer starts at the first view above the threshold and resets on any view at or below it, is updated on every active view before any early return, and the duration is converted through `clock_units_per_second`; `N=0` is the instantaneous B1 rule. `--inventory-tier-frac=F`/`--inventory-tier-bps=B` step the quote center B basis points toward the reducing side when `|position|/cap` reaches F (both 0 leave every recorded run unchanged): the D2 UP 12:30-15:30 state-conditional inventory arm -- a step, not the linear skew the as50 cell recorded as a negative control -- replay-only until its registered layer-2 bar passes. `--close-floor-ticks=N` with `--close-floor-frac=F` is the P1 exit-side floor (pre-registered 2026-12-12): while the position is carried (and, with F>0, once |q|/inventory_limit >= F) the reducing side may not be quoted closer than N ticks to the fair -- long: ask >= fair + N*tick, short: bid <= fair - N*tick -- and it is the last clamp, so it binds against the skew, the close-side walk-in, the wind-down and the hold timer. Both default 0 and leave every recorded run's geometry unchanged; replay-only (the live-key schema does not carry them), so a live file cannot set them. The 2026-12-12 pre-registered M=4 read closed without adoption: every floor arm lost 56-69% of the fills and 1.6-2x the daily sigma, and the reducing-side markout did not improve (the plain tier stays). The deep-band pair (pre-registered 2026-12-12) is the size/geometry answer: `--exit-size-frac=F` quotes the **reducing side** at F of its size while |position|/inventory_limit >= `--exit-state-frac` and the episode's adverse displacement (the mid's move against the position since the fill that opened or crossed into it) is under `--exit-state-ticks`, and neither #4 retreat (a jump freeze or a depth-depletion retreat on either side) is on -- the 16-tick displacement is the slow-drift half a 300 ms latch cannot see; `--entry-widen-ticks=N` moves the **adding side** N ticks further from the fair while |position|/inventory_limit >= `--entry-widen-frac`, raising the deep-band entry threshold without touching the exit liquidity. Both are replay-only (the live-key schema does not carry them), default off, and their unit tests pin the 16-tick boundary, the cross-zero episode reset, the #4 hook, the two-tick widening and the orthogonality. The 2026-12-12 pre-registered M=4 read closed without adoption: the exit-size arm lowered sigma 13% and the worst day but its mean fell -0.30 USD/day (SR 0.425, not above c10) and the trend days worsened; the entry widening cut the adding capture more than the adverse entries it avoided (SR 0.383). The plain 10/50 tier stays. The **state-routed exit** (pre-registered 2026-12-13) is the four-phase plan's Phase 2: `--state-routed-exit` reads the engine's own jump gate (a trigger on either side inside the frozen 30 s window is the drift state): the drift state turns off the quiet-state hold walk-in, suppresses the adding side, and -- above the 0.8 inventory band -- sends one reduce-only IOC bleed of the excess above the band (one flatten in flight); `--state-routed-no-taker` is the ablation (the same routing without the bleed). Both are replay-only (the live-key schema does not carry them), default off, and inert outside the active L2 maker (the drift-state hook is false in the base). The 2026-12-13 pre-registered M=4 read closed the line without adoption: the full routing lost -0.406 USD/day (Sharpe -0.099) and its own legs alone (the ablation) -0.194, because the jump trigger marks a reverting extreme -- stopping the adding side after it misses the bounce and the deep bleed sells it; the plain 10/50 stays. |
| closing-side give and cancel adds (P1-1, replay-only) | `--close-give-ct-on=N`, `--close-give-ct-off=M`, `--close-give-ticks=T`, `--cancel-adds-ct-on=N`, `--cancel-adds-ct-off=M` | the P1-1 decoupling of the closing side from the adding side on one `|position|` hysteresis pair in contracts (`1 ct = units_per_contract` engine units = 1e7 on the USDT swaps; absolute, not a fraction of the inventory cap): the latch arms when `|position| >= on` and stays armed until `|position| < off`; `on=N` is the entry threshold and `0` turns the rule off; `off=M` is the release threshold (`0` = no band, release below `on`; `off > on` is refused); a secondary flag needs its `on` (except the default `--close-give-ticks=1`). Both arms are replay-only: refused outside `l2_replay` and with `--live-orders`, absent from the live-key schema and every profile, and a run naming neither is bit-identical to Base. **1a closing-side give** (`--close-give-ct-on/off/ticks`): the closing side is the side that reduces `|position|` (long -> ask, short -> bid); while armed its **primary** quote is clamped to at most `--close-give-ticks` ticks behind that side's touch -- the touch is the best price on the closing side rounded inward to the tick grid (long: `ask <= ceil(best_ask/tick)*tick + ticks*tick`; short: `bid >= floor(best_bid/tick)*tick - ticks*tick`) -- moving only towards the touch and never inside or through it, so post-only is preserved (`T=0` joins the touch; default 1 tick). The adding side, the skew/inventory arithmetic and the layer spacing are untouched: extra closing layers keep their configured one-tick-per-layer spacing behind the compressed primary (the same primary-target convention as `--close-side-ticks`/`--close-floor-ticks`, so the best live closing quote is the one within the bound). A transition pulls only the closing side's working orders and re-places that side alone while the adding side keeps its resting quote (no full refresh and no adding churn); an already-compliant closing quote is left alone; release restores the Base geometry, and flat, a sign flip or `reset_view_state` clears the latch; standby and close-out are unchanged. **1b cancel in-flight adds** (`--cancel-adds-ct-on/off`): while armed every adding-side working order -- L1, L2 and any in-flight order, all in `open_orders_` from submit -- is cancelled and no new adding quote is placed; the closing side is never named by 1b, a repeated armed view asks for no second cancel (one request per order), and normal two-sided quoting resumes after `|position| < off` (immediately when no quote rests, else at the next refresh). On a view where Base itself would full-refresh, the cancel set includes both sides exactly as Base does; with 1a+1b the closing side is cancelled only by 1a's reprice. **Counters:** `[STRATEGY_METRICS]` adds `close_give_events`/`close_give_views` for 1a and `cancel_adds_events`/`cancel_adds_views`/`cancel_adds_orders` for 1b only when the matching flag is on; the default-off line is unchanged. |
| Phase-0 iteration policy (default off) | `--target-notional-usd=USD`, `--own-share-cap=S`, `--q-med-window-sec=W`, `--delta0-spread`, `--l5-guard`, `--l5-margin-bps=BPS`, `--l5-capture-ticks=T`, `--dyn-budget`, `--dyn-budget-vol-ref-bps=BPS`, `--dyn-budget-lo=R`, `--dyn-budget-hi=R`, `--dyn-budget-activate=always|inventory`, `--dyn-budget-activate-inv-frac=R`, `--dyn-budget-keep-skew-at-l0`, `--skew-curve=linear|convex|stepped`, `--skew-power=P`, `--skew-knee-frac=K` | The owner-pinned I1/I2/I3 mechanism (`private/docs/research/okx-iteration-plan-2026-12-19.md`), every flag off by default and none carried by a profile: a normal `l2_replay` with `--record-orders` or a live session evaluates them, a `--replay-orders` recorded-leg replay refuses them. **I1:** `--target-notional-usd=USD` sizes a quote `round(USD / (P x contract_size))` contracts (P the reference mid, `contract_size` the OKX ctVal in tokens: 10 on UP/DNA/NES), clipped to the instrument lot and minimum; **owner P1 (2026-12-20, merged v2 rule):** two constraints on that path, no second size mode — `--own-share-cap=S_MAX` (a fraction of the queue at or below 1; 0 = off; needs `--target-notional-usd>0`) caps each side at `S_MAX * q_med`, where `q_med` is the per-side rolling median of the displayed queue ahead at the candidate quote price over the trailing `--q-med-window-sec=W` seconds (default 60; the estimator warms once the window holds >= 3 samples and covers W/2 seconds, before which it falls back to the instantaneous q; a q_med of 0 leaves the share cap inactive; `floor_lot(S_MAX*q_med)` below the venue minimum suppresses that side), and the room lock caps the adding side at `L0 - |position| - Sum(same-side working/pending order qty)` (L0 = the effective inventory cap, I3-aware; working/pending = every order in the working set on that side from submit before the venue ack through its terminal report, reduced by partial fills, the room is split across the orders the view sends per adding side (1 primary + `--extra-layers`), so the total new add stays <= the room and `|position| + same-side working + new clip <= L0`, and max inventory cannot exceed L0; the reducing/exit side is never room-locked; room below the venue minimum suppresses the adding side); `--target-notional-usd` alone is unchanged (I1 equivalence), the hard cap and I3 still apply, and `--replay-orders` refuses the policy flags; the retired v1 standalone own-share mode (target-own-share with its USD ceiling) is gone; `--delta0-spread` sets the half-width to `max(1, floor(delta0/tick_bps + 0.5))` ticks (nearest tick, ties up, at least one), with `delta0 = 2 + max(17.583, AS5(q), 2.4*tick_bps) + c*sigma_short*sqrt(0.498)` bps, c=1 and `sigma_short` the shadow's 30 s EWMA (bps/sqrt(s)); the 5 s floor 17.583 bps is a floor, so E[AS] = max(17.583, 2.4*tick_bps); until sigma is warm the configured base spread stays. **I2:** `--l5-guard` makes the quote reduce-only silent (the adding side is not quoted and its resting quotes are cancelled; the reducing side keeps quoting; flat is fully dark) while `EV = capture_ticks*tick_bps - 2 - E[AS]` is at or below `--l5-margin-bps` (default 0; margin 0 means EV <= 0, restored at EV > 0) with `--l5-capture-ticks` default 3.0; the same per-view formula applies to every seat. **I3:** `--dyn-budget` sets `s = clip(sigma_ref/rv15, --dyn-budget-lo, --dyn-budget-hi)` (rv15 = RMS of 1 s mid log returns over the trailing 900 s, x sqrt(60), bps/sqrt(min), 15-min warm-up; sigma_ref `--dyn-budget-vol-ref-bps` default 25.94), `L_eff = min(L0, round(L0*s))` with L0 the inventory cap and `C_eff = min(C0, round(C0*s))` with C0 the seat's dyn-off skew comfort (`skew_limit` when set, else the inventory cap: UP 50, NES 50, DNA 147; z = q/C_eff), the clip/order size unchanged, both only tightening, the hard layer untouched; until rv15 is warm s=1. The replay-only Line-C condition arms (owner round 10) default to that always-on behaviour: `--dyn-budget-activate=inventory` applies `s` only when `rv15 > sigma_ref` AND `|position|/inventory_limit >= --dyn-budget-activate-inv-frac` (default 0.5; 0 to 1), else s=1 with L_eff=L0 and C_eff=C0; `--dyn-budget-keep-skew-at-l0` keeps the skew denominator at the configured comfort (`C_eff = C0`, UP z=q/50) while only `L_eff` scales; the capitalised `-L0` is accepted as a parser alias. **Owner P1 skew curve (2026-12-20, replay-only, default linear = the recorded arithmetic):** `--skew-curve=linear|convex|stepped` replaces the inventory ratio `u = position/comfort` (`C_eff` when I3 is on, so it is I3-aware) in the inventory shift with `f(u)`: `linear` `f(u)=u`; `convex` `f(u)=sign(u)*|u|^P` with `--skew-power=P` (P >= 1, default 2); `stepped` `f(u)=sign(u)*max(0,|u|-K)/(1-K)` with `--skew-knee-frac=K` (K in [0,1), default 0.5; zero skew below the knee, linear to full at |u|=1). The tier/neutral-band gates still read the raw `u`; the curve is refused outside an l2 maker, outside `l2_replay`, with `--live-orders` and in `--replay-orders`; it is not a live key (no schema row, no profile). `[I1]` adds `inv_ratio`, `skew_ratio`, `skew_curve` (0/1/2), `skew_power`, `skew_knee_frac`. The decisions are logged at info as `[I1]`/`[I2]`/`[I3]` lines (field names and units: price, tick_bps, sigma_short_bps, q_ct, e_as_bps, delta0_bps/ticks, size_ct, notional_usd; ev_bps, margin_bps, silent, add_blocked; rv15, sigma_short, s, L0_ct, L_eff_ct, C0_ct, C_eff_ct, clip_ct, active, keep_skew, inv_frac, q_over_l0) on placement, on change and at least once per 60 s of market time while the flag is on. |
| Chain 1 USD-ized cap (live key `engine.usd_cap_k`) | `--usd-cap-k=K`, `--usd-cap-stop-mult=S`, `--usd-cap-exposure-mult=E` | The USD-ized position cap is a **live key** since `ops/up-live-usd-cap` (`engine.usd_cap_k`, default 0 = off; `--usd-cap-k` is accepted on `l2_replay`, `ws` and with `--live-orders`): absent/off is bit-identical to the contract cap. With `--usd-cap-k=K>0`, `L_max,USD = K * N0` with `N0 = --target-notional-usd` (required > 0), and the contract cap is recomputed on every view at the reference mid `P = 0.5*(bid+ask)` -- the same price the I1 clip reads, so the conversion is causal (no look-ahead) -- as `L0_ct(P) = max(1, floor(K*N0/(P*ctVal)))`, where `ctVal` is the instrument's contract size in tokens (UP 10; 1 ct = 1e7 engine units). The floor keeps the contract cap at or below `L_max,USD`; the 1e-9 epsilon only absorbs a binary division landing a hair under an integer at the exact anchor. `L0_eff` feeds every `risk_limit()` consumer (hard cap, clip taper `u`, room lock, onesided/layer/entry-widen/state-taker/close-floor gates) and the A-S comfort (which follows the effective cap unless `--skew-limit` names a separate comfort); with `--usd-cap-k` on, the I1 room lock is active even without `--own-share-cap`, preserving `abs(position) + same-side working + new clip <= L0_ct(P)` so max inventory cannot pass `L0_ct(P)` at a fixed mid. The session risk envelope is linked: `kill_switch_loss_usd = s*L_max,USD` and `max_exposure_usd = e*L_max,USD`, with frozen `s = 32/17.20 = 1.860465` and `e = 132.8/17.20 = 7.720930` (the 1x K=4 anchor: K=4/N0=4.30 gives `L_max,USD = $17.20`, `L0_ct = 50 ct` at P=0.0344, stop `$32.00`, exposure `$132.80`). A profile carries both linked limits: with `--usd-cap-k>0` an explicit `--kill-switch-loss-usd`/`--max-exposure-usd` is **accepted only when equal to s*K*N0 / e*K*N0 within 0.01** and refused otherwise naming both values (absent on the CLI it is derived); the live reader (`tools/live/live_config.py`) requires both in a profile and omits `--inventory-limit`, because the per-view `L0_ct(P)` replaces the profile's `inventory_limit` placeholder (the schedule-row cap is overridden too). `--usd-cap-k` needs `--target-notional-usd>0`, composes with `--own-share-cap` (share cap + room lock) and `--dyn-budget` (which tightens the USD cap as `L0`), and still refuses a CLI `--inventory-limit` as an ambiguous pairing. The two multipliers `--usd-cap-stop-mult`/`--usd-cap-exposure-mult` are **live keys** since `research/up-live-keys` (`engine.usd_cap_stop_mult`/`engine.usd_cap_exposure_mult`, OWNER_ONLY, profile/install-only; defaults 1.860465/7.720930 = the 1x K=4 anchor, bit-identical when absent; a native profile sets its own s/e, e.g. 0.5/1.5 -> stop $25.80 / exposure $77.40 at K=12, N0=4.30); naming them needs `--usd-cap-k>0`; 0 on the key is the off sentinel. `[I1]` keeps every existing field and appends `l_max_usd` and `L0_ct` when on; a cap change also forces an `[I1]` line. |
| NES-native aging clocks, activity clock, ∫u dt budget and tick-scaled skew (live keys; diffusion/min-adverse/min-s replay-only) | `--aging-add-stop-clock`, `--aging-activity-short-s`, `--aging-activity-median-s`, `--aging-activity-lo`, `--aging-activity-hi`, `--aging-add-stop-tick-scale`, `--aging-add-stop-max-s`, `--aging-budget-u-s`, `--aging-budget-taper-p`, `--aging-budget-taper-min`, `--aging-budget-clock`, `--aging-budget-tick-scale`, `--as-skew-ticks`, plus replay-only `--aging-add-stop-diffusion-k`, `--aging-add-stop-min-s`, `--aging-add-stop-min-adverse-bps` | The UP final-switch clocks/budget/skew; see the dedicated paragraph below for semantics, defaults and dependency refusals; all live keys are profile/install-only or agent-tunable per the registry table above. |

| the halt | `--pause-ticks-per-second=D` | the threshold of `ActiveL2MarketMaker`'s volatility halt, which is **9.0 and always on** in every recorded run. **Measured 2026-11-28 UTC after the divisor fix, the parameter is a lever and the frozen value is the best of the three tested**: on the frozen cell over 2026-11-16..22 the closed medians read **+16.82 at 9**, +13.85 at 20 and +11.79 at 50 (about off), positive days 6 of 7 against 6 and 5, and the pause counts 45 / 8 / 0 say the lever is what moved them -- so loosening it costs 5 bps of median, and the sentence this row used to carry ("every value from 1.0 to 50.0 lands in the same place") was a property of the divisor defect and is **withdrawn**. What the sample does not say is where the optimum is below 9. A large value is what turns it off, and `0` leaves the strategy's own 9.0 so a run that does not ask for it is unchanged **Default aligned 2026-12-21 (D4)**: the schema and `AppConfig` default is **9.0 ticks/s**, the strategy's own threshold, so an omitted flag and the engine agree; an explicit `--pause-ticks-per-second=0` beside `--pause-bps-per-second>0` is the off sentinel (not a second ruler), and 0 alone still leaves the engine's 9.0. |
| the halt on the price's ruler | `--pause-bps-per-second=B` | the same halt in **bps a second**, converted at the current mid with `speed_bps = volatility_ticks_ * tick_size / last_mid_ * 1e4` and checked `>= B`; the bps branch is taken whenever `B > 0`, ahead of the tick threshold. It is the form that can travel between instruments, since one tick speed cannot: at a 10-bps tick (tick 0.1, mid 100) 5 ticks a second is 50 bps/s, and at ~28.3 bps/tick (0.034-0.035) 6 ticks a second is ~169.7-169.8 bps/s, while 6 ticks a second reads 23-59 bps/s across old75 and 53-132 bps/s across 7w. The two flags are **one halt on two rulers and are mutually exclusive** -- the parser refuses a command line that names both, because a row has to say which ruler its number was measured on; a seat file carries one, and `tools/live/live_config.py --check` now refuses a profile with both positive (the engine would exit at ExecStart). `--pause-bps-per-second=60 --pause-ticks-per-second=0` is a valid arm form: 0 on the tick ruler is the off sentinel, not a second ruler (`--pause-ticks-per-second=0` alone leaves the strategy's own 9.0 ticks). **Built 2026-11-29; pre-study registered 2026-12-21**: the offline pipeline runs `--pause-bps-per-second=60|100|170 --pause-ticks-per-second=0` on the current Bk (jump-formula) base against the tick baseline, with results pending; no profile or live change is made by this row. The earlier bar (Tier 1 #10: the 6-against-9 ordering re-derived in bps/s on UP's sixty days, then one threshold carried across BLUR/DNA/BABY with no pause count exploding on one instrument and vanishing on another) remains the cross-instrument follow-up **Aligned 2026-12-21 (D4)**: the tick default is now the engine's 9.0 in schema/`AppConfig`; the bps branch still takes precedence whenever `B>0`, and only an *explicitly named* positive tick beside `B>0` is refused as naming both rulers (an explicit tick 0 is the off sentinel; a bps-only run keeps the default 9.0 ticks that the bps branch supersedes). |
| the reduction slice | `--inv-above-frac=F` | how long the position sat at or above `F` of the `--inventory-limit` cap, and what the marked net did in that time: `[EXECUTION]` prints `inv_above_frac`, `seconds_above_inv_frac` and `pnl_bps_above_cap` when the flag is above zero, and nothing when it is not, so every recorded line stands. The sample is taken after each event's own effects, on all three entry points (the generic reader, the L2 view and the L2 trade -- a fill arrives on the last and a slice hooked only on the first measures nothing on the mainline, found by its own test). The PnL is a difference of two marks of the run's own net, marked by the slice itself because `advance_mid` marks only for an armed kill switch, so a carried position is priced as a carry rather than at its entry. `--inv-above-frac` without `--inventory-limit` is refused: a fraction of no cap is a fraction of nothing. Built 2026-11-30; the two-value smoke on 2026-11-26 at 100 ms read **41.8 book seconds and -9.57 bps above the 50-contract cap** against **242.8 seconds and +14.05 bps above the 100-contract one** -- the same day, both signs |
| repricing | `--amend-instead-of-cancel`, `--amend-deadband-ticks=N` | move a quote in place instead of pulling it and placing it again: one round trip instead of two, and the order never leaves the book. What it costs is the queue position at the old price, because the amended order lands at the back of the level it moves to; a layer behind a primary keeps the cancel path, since folding it onto the primary would collapse the ladder. The venue leg was measured at **83.2 ms p50 against cancel-and-place's 163.1**, and this replay's engine amends in place, so the request is a queue reset rather than a cancel. For the maker, `--amend-deadband-ticks` is how far the target must retreat before the amend fires: **2.0 by default**, which is the deadband the recorded arm was taken with, and `1` is the arm registered against it because the symmetric version amended on a single tick, took fills from 26 to 49 a window and the closed median from +9.83 to -5.92. On `execution_l2` the same flag is the resting child's **follow**: it moves with the near touch, both directions, at **1.0 tick by default**, because a child that does not follow a tick is not at the touch and the parent still has to be worked -- and an engine without an amend answers with the cancel it replaced, after which the slice is posted again rather than crossed |
| the state | `--amend-on-toxicity`, `--toxicity-imbalance=N` | the switch between the two measured repricing arms: the cancel path while the book is calm and the two-tick retreat amend while it is toxic, where toxic is the mid's range over `--jump-window-ms` past the active jump ruler (`--jump-ticks`, `--jump-bps` or the tick-scaled `--jump-bps-per-tick`; active_l2's detector, no cooldown needed) or the recent flow past `N` of one side (default 0.9, i.e. 95 per cent of the last thirty-two prints). Off by default; the two branch counters are in the strategy's own metrics, because a state that never fires reads exactly like a switch that does nothing. **Measured 2026-11-26**: on UP 11-16 the arm took **9,571 amends** against **13,707** cancel-path refreshes, and across UP, NES and PROS it lifts the per-fill capture (+0.37 bps of closed median on UP, +5.16 of net on NES, +1.39 of closed median on PROS) without losing a fifth of the fills and without converting a day -- PROS stays at 4 of 7 and UP's positive closed days fall 5 to 4. **At ten contracts on UP (2026-11-26) it buys the tail and pays the median**: the worst net day goes from **-202.88 to -76.38 bps** -- 126 bps, the widest tail improvement any arm in the family has read, because the carried inventory falls from a -168.76 bps mark to -6.38 and the loss becomes a quote loss -- while the closed median falls to **+2.05 on 4 of 7**, the settled median turns **-9.42** and the dispersion gate fails on both conditions. Refused at that size, and the next registration is a stricter definition with both halves in its bar |
| the wind-down | `--wind-down-skew-minutes=M`, `--wind-down-end=HH:MM`, `--wind-down-skew-ticks=T`, `--wind-down-adverse-bps=X` | the maker's own inventory skew for the last minutes of a named session: the adding side stops opening and the closing side walks in towards the touch, up to `T` ticks (one by default), in whole ticks as the clock advances. The end is a UTC clock because a strategy inside a replay cannot see where the replay stops -- `--close-out` only runs when the input ends. Both are off by default and both are refused on a strategy that does not carry the layer. The closing side is exempt from `--advance-debounce-ms`: a deadline outranks a debounce. `X` makes the skew **conditional**: it starts only when the carried position is marked against us by at least X bps, and a favourably marked tail is left to settle. **Measured 2026-11-26**: the median absolute residual falls from 50M and 20M units to **zero on both seats** at a settled median of **+6.00 against +12.75** (UP) and **-10.24 against +0.51** (NES) -- the tail can be worked, and this week's mark did not repay it. **The condition was then wired and asked at ten contracts (2026-11-26) and it is refused too**: it selects the adverse days exactly (three of them reproduce the unconditional arm bit for bit) and the arm still reads a closed median of **-2.13 on 3 of 7** against the control's +10.32 on 5, with the worst day at **-123.02 against -34.12** -- the skew sells into the run rather than avoiding it, and the carried mark does not predict the tail's direction (11-16 and 11-21 were both marked in our favour; the skew helped one and cost 27 bps on the other) **D1 (2026-12-21):** `--reduce-only-exit` is the wind-down's taker leg and binds only with an explicit wind-down clock (`--wind-down-end` + `--wind-down-skew-minutes`); without both it is inert and startup prints a warning instead of refusing, so NES's current profile (`reduce_only_exit: true`, no wind_down keys) keeps its existing two-sided quoting bit-for-bit; partial forms (end without minutes, minutes without end) are refused by name. |
| the A-S reservation skew | `--as-skew-bps=B`, `--as-skew-ticks=N` (live key), `--session-start=HH:MM`, `--wind-down-end=HH:MM`, `--as-skew-steady`, `--as-skew-vol-scale-ref=R`, `--as-skew-vol-scale-ref-bps=R`, `--as-skew-inward-round` | Avellaneda-Stoikov's time-decaying reservation skew, folded into one bps figure: `as_skew_shift = skew_ratio * (B/1e4) * fair * clock * scale`, added to the proportional inventory shift (not replacing it); `clock` is 1 for `--as-skew-steady` (a 24/7 seat's constant tau) and otherwise the session's remaining fraction `(end - t) / (end - start)` clamped to [0,1], with the view's own UTC clock read from the session start `--session-start=HH:MM` and the close `--wind-down-end=HH:MM`. The finite-session form therefore needs a positive `--as-skew-bps` **and** both clocks (the same `--wind-down-end` the wind-down reads); with neither the clock nor steady, or with only `--as-skew-bps` alone, the A-S term is a silent no-op. `--wind-down-end` accepts 00:00-23:59 UTC (24:00 is refused; use 23:59 for a near-full-day close), and `--session-start=00:00` is a valid midnight start: unset is the -1 sentinel, fixed 2026-12-21 after the finite clock was found inert when the start was treated as 0. The last occurrence of a repeated `--session-start` wins, so name the clock once (or place it after any base default; p1-replay's runner appends `--session-start=00:00`, which overrode an arm's 00:01 and is the other half of that inert observation). `--as-skew-steady` alone sets `clock=1` and needs no session clocks. `--as-skew-vol-scale-ref=R` scales B by `clamp((sigma_local/R)^2, 0.5, 2.5)` from the maker's own flow volatility; `--as-skew-vol-scale-ref-bps=R` is the same reference in physical bps/s (`volatility_ticks * tick_bps / R`), one ruler in two units with the tick/s form (the parser refuses naming both). The bps form exists because a tick change moves the flow's tick speed by the tick ratio: at 0.00001 the same 12-22 tape reads ~10x ticks/s, so R=5 ticks/s moves the scale distribution from 95.9% at the 0.5 floor / 0% at the 2.5 clamp to 68.9% floor / 22.3% clamp, while 125 bps/s (= 5 old ticks/s at 0.04) holds the physical ratio (2026-12-26 UP c2 tick audit). `--as-skew-inward-round` moves the closing side a whole tick in at 0.3 of a tick. `--as-skew-bps`/`--session-start` are replay-CLI-only (not schema keys, no profile); the live activation path is a non-zero schedule-row skew (owner-only) with `as_skew_steady` for a 24/7 seat. `skew_curve` reshapes `f(u)` in both parts. Default off; a run naming none is unchanged `--linear-skew-off` (its own row) zeroes only the proportional term, so the A-S term can be isolated; do not try to disable the linear skew with a huge `--skew-limit`, which shrinks the A-S `u` too. **D2 (2026-12-21):** a clockless A-S term is refused by name: `--as-skew-bps>0` needs `--as-skew-steady` or a finite `--session-start=HH:MM` with a later `--wind-down-end=HH:MM`; a non-zero schedule-row skew has the same requirement, and a live profile needs `engine.as_skew_steady: true` (the finite clock is replay-CLI only; `live_config --check` refuses otherwise). |
| separating the skew terms (full-stack glue, live key) | `--linear-skew-off` | the live switch `engine.linear_skew_off` (the 87th key when added; OWNER_ONLY, live_tunable; bare `--linear-skew-off`, default off; `=1`/`=0` accepted for arms files and on replay). It zeroes **only** the proportional inventory shift `skew_ratio * half_width`, while the A-S time-decay term keeps `skew_ratio` and the comfort denominator (`skew_limit` when set, else `inventory_limit`; L0 unless `--skew-limit`). This is the safe way to turn the linear skew off: a huge `--skew-limit` shrinks `u = position/comfort` for **both** terms, so A-S under a huge `--skew-limit` stays dead; use `--linear-skew-off` with normal comfort instead, and for a live seat activate A-S with a non-zero schedule-row skew plus `as_skew_steady: true` (the C1_as10 profile `profiles/up_c1_as10.yaml`: `linear_skew_off: true`, `as_skew_steady: true`, day row skew 10). The flag does not change comfort, the A-S clock or `--skew-curve` (which still shapes A-S). `[I1]` appends `linear_skew_off=1` when on and is byte-identical when off. It was replay-only at `2d5e1ad` and became the live key on the owner's 2026-12-21 18:49 HKT C1_as10 directive; replay behaviour is unchanged |
| the hold-timer | `--max-hold-seconds=S`, `--hold-skew-ticks=T` | once a position has been carried past `S` seconds, the side that closes it walks in towards the touch by `T` ticks -- the position-age analogue of the wind-down, keyed to how long the tail has sat rather than the clock. Both off by default (`S=0`); the point is to cut the inventory carry's variance, the window's 10x term, by shedding a stale tail before its carry keeps compounding. Not yet measured -- the bar is a shallower tail with the median not below the control |
| sizing | `--max-depth-ratio=F`, `--depth-ladder-max=N` | no rung larger than F of the same side's displayed **touch** size, and a quote above that cap split into up to N rungs one tick apart, with the excess dropped and counted (`depth_capped_rungs`, `depth_unquoted_quantity`). The case is the size wall the fine-tick branch hit -- BLUR at thirteen ticks reads +31.74 bps closed at one contract, +23.66 at ten and +9.32 with a net of -2.87 at a hundred. Off by default, refused together with `--extra-layers` (two ladders), and refused on a strategy that does not quote. **Measured 2026-11-26**: at a **0.15 cap with one rung** BLUR's hundred-contract cell reads a closed median of **+43.76 on 5 of 7 days**, identically under `conservative`, against the uncapped arm's +9.32; **four rungs instead of one destroys the cell** (38 fills to 6, +9.32 to -2.15) because the rungs sit behind the quote the sweep reaches, and NES at ten contracts is worse than its uncapped control either way -- so the lever is a fine-tick one **D5 (2026-12-21):** `--depth-ladder-max` defaults to the engine's **4 rungs** in schema/`AppConfig` (was 0 vs 4); an omitted flag keeps 4 and a run citing it without `--max-depth-ratio` is still refused, while `--max-depth-ratio` alone uses the 4-rung default. |
| layer geometry | `--layer-step-bps` | the step between extra layers in basis points of the reference price; `0` leaves one tick a layer, which on a 0.76 bps tick puts the second layer almost on the first layer's price. **2026-12-26 UP c2 tick audit:** at a 0.03925 mid one old 0.0001 tick is 25.48 bps (the live c2 second layer sits one tick = 25.48 bps behind the primary) while one 0.00001 tick is 2.55 bps, so a tick-hardened profile writes `layer_step_bps: 25` (10 fine ticks = 25.48 bps); the flag was cold before this review. |
| the trend line's signal | `--trend-signal=ewma\|burst`, `--trend-burst=ticks=T,window_ms=W,obi=F,hold=VIEWS` | `ewma` is the recorded fast/slow cross of the midpoint and the default; `burst` replaces it with the event the maker's halt fires on -- a mid range of T ticks inside W milliseconds of **book** time -- taken only when the displayed-depth imbalance is F of one side on the same sign as the move, and held for `hold` views with the framework's stop, time stop and cooldown still above it. Its entry stays `--trend-entry=side=own --post-only`, where the fee reads exactly 2.00. Measured 2026-11-26: NES 5 of 7 positive days at +2.12 closed, UP 1 of 7 at -5.18, both under the +4.00 round trip, and the family is sealed |
| risk | `--max-position`, `--max-exposure-usd`, `--kill-switch-loss-usd`, `--fat-finger-bps`, `--max-orders-per-second` with `--order-burst`, `--kill-switch-reduce-only` with `--reduce-only-offset-ticks=N`/`--reduce-only-taker-after-s=X` | `--max-exposure-usd` is enforced once named and reported either way; `--kill-switch-reduce-only` turns the loss latch into a reduce-only halt instead of a stop: the opening side goes silent, the closing side keeps quoting clamped to the carried position (`--reduce-only-offset-ticks=N` leans it in, `--reduce-only-taker-after-s=X` lets it cross the spread after X seconds without a reduction), and a flat position cancels everything and stays silent |
| account | `--starting-cash` | the cash the account opens with (default 1000), which is also the exposure ceiling; a live run against a funded account passes the venue's balance, or `venue` to read it off the account at start (which makes the at-start `[RECON]` a tautology, so the at-end line is the accounting check) |
| fills | `--participation-limit`, `--time-in-force`, `--post-only`, `--arrival-share`, `--queue-chunks`, `--queue-seed` | the queue model is the seventh positional argument, not a flag; the kind of order is what the venue's `ordType` says, so `--post-only` is `post_only` and an IOC is `ioc` rather than a limit that rests |
| latency | `--order-latency-us`, `--cancel-latency-us` | holds the order or the cancel for N microseconds, **converted into the market clock's own unit** (`clock_units_per_second`), so `100000` is 100 ms on a millisecond cut: the flag's unit is the flag's and the clock's is the clock's, and adding the number raw made every OKX run a thousand times slower than it said (measured 2026-11-28 UTC). Without a latency `--post-only` changes nothing in a replay, because the quote and the book are the same event and nothing is marketable on arrival. With a latency a quote that lands in a book that moved is declined, which is the whole of the flag's effect -- and why a replay without one cannot measure it. A cancel naming an order the venue has not received yet is held and applied when the order lands, which is the case a market maker's requote meets on any link where the two legs share the delay |
| fees | `--maker-fee-rate`, `--fee-schedule` | a schedule names `min`, `regulatory`, `clearing`, `audit`, `rebate`, `commission`; every term is zero unless named |
| gates | `--markout-cover`, `--flatten-band`, `--markout-horizon` | `--markout-cover` needs `active_l2`; `--markout-horizon` moves the cycle count behind the markout itself. `--flatten-band=N` (units, one UP contract = 1e7) reduces a position above N with a **conservative taker order**: the order is IOC and reduce-only, a run-level `--post-only` does not override it, and the in-process matcher fills it down the displayed ladder at the instrument's taker fee -- at most each level's displayed size (times `--participation-limit`), at that level's price, so the walk pays a worse price for every level past the touch instead of the touch price for any size. The feed does not know about the run's own fills, so a level's consumed quantity is cumulative against the displayed size (the same display is never traded twice, and only a larger display is new liquidity), a reduce-only order sized below the venue's minimum is rounded up to it the way the venue rounds a reduce-only order, the flatten's size is the excess above the band, and only one flatten order is outstanding at a time (the strategy waits for its terminal report before sending the next: a burst of queued reductions each filled its own size and overshot the position from -270 to +8,011 contracts on 2026-11-14 before the guard). The ladder is the market view's top ten levels, refreshed on every event; the replay's `[Mode]` line prints the `taker_fee_rate` the fills are charged. **Measured 2026-12-12**: before the taker path the flatten order was Gtc and `--post-only` cancelled it, so the flag took nothing back in an `l2_replay` run (11,757 flatten orders in a day, `taker_trade_count=0`); after the change the 2026-10-30 flat arm at 10/50 sends 74 flatten orders, books 77 taker fills (taker fees 0.4328 USD) and settles +0.7038 against the plain 10/50's +1.3696. The in-process taker path is replay-only: a live flatten is a reduce-only market order on the venue. |
| output | `--metrics`, `--trace-order`, `--record` | each adds a line or a file and changes no number |
| the one that does change a number | `--close-out`, `--close-out-cross-bps` | flattens the carried position at the touch and prints `[WIND-DOWN]`, so `[PNL]` becomes realisable instead of a mark; the band puts the closing IOC through the midpoint for a live venue whose book is not the market leg's last snapshot |
| live stop vs boundary close (2026-12-30) | `--close-out-on-stop`, `--close-out-on-boundary` | the live SIGTERM stop default is cancel-only (`--close-out-on-stop` default false; the 2026-12-30 stop with `close_out:true` flattened 65 residual contracts); `--close-out-on-boundary` (default true) keeps the scheduled STANDBY boundary close behind the legacy `--close-out` master; a reload or patrol `apply=now` never closes; `--close-out` still drives a replay's end-of-feed close |
| hot reload (Phase 2, 2026-12-31) | `live_config.py --write-reload` v2 sidecar (SIGHUP) | a complete, versioned, hash-verified hot snapshot the engine validates whole-file and applies at the next safe point: N0/K/stop/exposure, refresh bps xor ticks, skew, operator `mode=active|drain|schedule` + `owner_go` (an upsize needs the token and `source=operator`), the schedule table; a reload never closes/flattens, never clears HALTED/kill/dirty/adapter-cap, arms drain before swapping, and atomically rewrites `runtime-<seat>.json` in the same transaction; non-hot fields are restart-required and refused by name. See `docs/LIVE_OPS.md` |
| stale data (A1, 2027-01-01) | `--stale-data-timeout-ms=N` | **`ws` only**: default **15000 ms**, `0` disables; an explicit flag on `l2_replay` or the legacy replay is refused by name like `--idle-wait-us`, and the default is inert on a replay (replay parity untouched). A live session whose consumer has received no market event for N ms on its local monotonic clock pauses quoting and cancels its working orders once; the next market event clears the pause, the first fresh view re-quotes, and a later silence can trigger again. It is not the strategy's `max_quote_age` (a quote-refresh age in market views; a silent socket never refreshes a view). CLI-only, not a profile/registry key. See the section below for the exact log lines and the close-out/kill/reduce-only rule |
| adopted start (Phase 3, 2026-12-31) | `--starting-position=venue-adopted`, `--adopt-over-cap=refuse|drain` | `ws` + `--live-orders` + `--starting-cash=venue` only; default `flat` (the flat path is unchanged). The engine probes `PENDING_INST` read-only, cancels only this instrument's pending to zero, reads `POSITION_FULL` until two readings agree (re-checking pending), reads opening equity and bounds `|q|` against `L0_ct(mark)` and `max_exposure_usd`; over-bound refuses by default, `drain` adopts closing-side only; unknown refuses before any quote; adoption basis is opening venue equity + adoption mark, `entry_fees=0`, aging seeded at adoption; at-start recon is a tautology, at-end is the check. See `docs/LIVE_OPS.md` |
| the reduce-only exit | `--reduce-only-exit` | inside the wind-down the closing side becomes a taker at the touch, for what is carried and never more: it flattens instead of walking, never opens the other side and never flips, and `--close-out` stays the fallback for a partial fill. Off by default, so every recorded wind-down row stands. **Measured 2026-12-01** on the seat's 28 days at `01:30-04:30`, `(19,70)`, clip 1, 100 ms, the L4-open 26: the exit leaves a median position of **1 contract against 3** and costs **+3.07 bps on the settle line, -0.40 net bps and +0.0065 USD a day** against the passive wind-down -- cheaper than the recorded market close (10 contracts **-7.67 bps**, 50 **-11.55** at 04:30) but not free **D1 (2026-12-21):** requires the wind-down clock; inert without it (warning, no refusal) so NES's current profile is unchanged; explicit `--wind-down-end` + `--wind-down-skew-minutes` activates the existing taker path. |
| the handover a replay cannot fill | `--settle-residual`, `--settle-taker-bps`, `--settle-slippage-ticks` | prices the leftover position against the far touch plus N ticks with a taker fee and prints `[SETTLE]` **beside** `[PNL]`; needs one book, and off by default leaves every recorded line where it was |
| session | `--snapshot-out`, `--snapshot-in` | **`l2_replay` only**: a session is written and resumed against a replay's own clock, and `ws` refuses both -- a live session reconciles against the venue instead (`[RECON]`). See below: the account comes back, the strategy's own state does not |
| continuous replay (research-only) | `--continuous-replay` | **`l2_replay` only, without `--live-orders`, and needs `--schedule`**: the default-off segmented-session carry. In the recorded window mode every `standby`/`active` boundary resets the strategy's view state and entering `standby` runs the close-out (`--close-out`), because each window is a fresh process. With the flag on, an internal standby gap is a pause instead: the run start and the **first** active window are still cold (a fresh session), every later boundary carries the position, average entry, aging clock (`position_opened_ts_`/`last_reduce_ts_`), activity aging clock and `int_u dt` budget (`aging_activity_*`/`budget_*`), and the view/quote state a reset would clear (`q_samples`, flow/volatility, jump/depth/ML state, latches, `last_fair_price_`, `last_placed_*`); entering `standby` pulls quotes through the normal cancel path but does not flatten, and the feed-end `--close-out`/`--settle-residual` still closes out. The schedule itself is unchanged. Off, every boundary behaves exactly as before (byte-identical) |
| order leg | `--record-orders`, `--log-book-queue`, `--log-shadow-state`, `--replay-orders` | see below: one file per venue, the reader that replays it, the clock it replays on, and the opt-in book-side queue and V1 shadow columns |
| live order leg | `--live-orders`, `--venue-endpoint`, `--venue-max-orders`, `--venue-orders-per-second` | see below: the venue becomes the relay's order channel; the first three are required together and only `l2_replay` and `ws` take them, and the rate is optional beside the session cap |
| signals | `--trend-params`, `--trend-entry` | `--trend-params` is the non-market-making line's EWMA cross and its exits, and `--inventory-limit` doubles as the size of a full signal; `--trend-entry=side=own` prices its clip on our own side of the book so it rests and pays the maker rate, and `max_age=VIEWS` cancels an entry nobody hit |
| threads and pacing | `--feed-thread`, `--ring-capacity`, `--profile-stages`, `--live-pacing` | see below: the first three report the hand-off; pacing replays against the wall clock and reports `[LIVE]` |
| paper trading | `--paper-broker` and its five fault flags, `--order-gateway` and its two | see below: they put a component between the strategy and the venue |
| execution | `--parent`, `--algo`, `--algo-entry` | needs the `execution_l2` strategy |
| two books | `--symbol-b`, `--trades-b`, `--depth-b` | see below: one account, two venues, three extra lines |
<!-- --8<-- [end:flags] -->

`--close-out` is the one flag that changes a number rather than a line: it is in the table above, and what it does to
`[PNL]` is in [what a run's numbers leave out](using/06-reading-the-output.md#what-a-number-in-that-line-leaves-out).
Its companion `--close-out-cross-bps=N` puts the closing IOC N basis points through the midpoint; 0, the default, is the
touch every recorded run uses. A live venue needs the band because its book is not the market leg's last snapshot: a
touch from a second ago can be on the wrong side of the venue's best price, and the IOC then closes nothing
(`no_liquidity=1`). The band has an upper bound the venue enforces: the closing sell must stay above the venue's price
floor, which is 0.5% under its mark. The demo's 2026-11-17 40 bps run crossed that bound -- the market leg's mid 64,250.9
against a mark of 64,368.86 put a 40 bps sell at 63,993, under the 64,047 floor, and the venue refused it; 20 bps sits at
64,122. The fill is still the venue's own best price, so the band is the ceiling `spread_bps` reports, not the price the
exit gets.

A replay that also passes `--post-only` cancels both close orders: the global add-liquidity rule marks the flatten
order post-only and a post-only IOC never fills, so the residual stays on the ledger and settles at the bid. That is
the convention every recorded probe and stress run was measured under. `--flatten-reduce-only` marks the flatten order
reduce-only in replay as it already is on a live venue, so the close crosses the book instead; off by default, it
changes no recorded number and exists for stop-loss and tail measurements that need the exit to be real. With the flag
on, the close that runs after the feed has ended is delivered at the last book as well: its arrival is one order
latency past the tape's last event and a replay has no later event to advance the clock with, so the reduce-only
market order used to stay in flight and the residual settled at the end-of-day bid anyway (measured 2026-12-24: a
250 ms close-out never filled). Flag-off runs are not delivered and keep that recorded convention. A live close needs
none of this: the live flatten is already a reduce-only market order, the `--post-only` override never applies to a
reduce-only order, and the live session's venue pump outlives the daily standby close (the close-out used to clear
it, which sent a later kill-switch exit down the replay branch -- fixed in the same commit; the audit is
`private/docs/research/okx-live-flatten-path-audit-2026-12-24.md`).

`--settle-residual` is the exit a replay cannot print. Once the input ends the touch is a displayed quantity no print
restores, so the closing IOC above finds no counterparty, fills nothing, and the residual is marked again -- measured on
2026-11-25, `--close-out` over an eight-hour window returned numbers identical to the same run without it, to the last
digit of every column. The settlement prices what a session that must hand over would pay instead: the far side of the
touch, `--settle-slippage-ticks` (default 1) further out, and `--settle-taker-bps` (default 5) of taker fee on the
notional crossed, reported as `[SETTLE]` with `settle_cost_usd`, `settle_cost_bps` and the marked result with that cost
taken out (`settled_net_usd`, `settled_net_bps`). It does not book a fill, so `[PNL]` keeps its own definition and the
ledger keeps the position the run actually left -- two numbers, one definition each. A two-book run refuses it, because
the two books would be settled separately and the account's line cannot say which leg would be crossed.

## The nine whose semantics need more than a line

**Two books.** Each symbol gets its own book, decision layer, venue and pipeline, and they share one account. The four
readers are merged by timestamp with ties going to the stream listed first. Three things change in what is printed: one
`[EXECUTION]` line per book carrying `symbol=`, one `[BOOK]` line per book, and one `[EXPOSURE]` line for the account whose
legs are valued with their own instrument's face value. `[PORTFOLIO]` prints once and each book prints its own
`[PNL] symbol=..`, taken where the account's totals are written so the legs add up exactly. The broker, the gateway,
`--metrics`, `--parent`, `--record` and `--funding-rates` are *refused* with a second book rather than applied to one of
the two.

**The recorder.** `--record=PREFIX` writes `PREFIX_trades.csv` and `PREFIX_depth.csv` in the replay's own shapes, so a
paced session or a live feed becomes a file this binary replays; `verify_l2.sh fast` records the 200k slice, replays the
recording and requires every number to match. Three limits: the readers' own running ids for a snapshot and a batch are
not written (the formats have no column for them), a stream that is both a snapshot and a batch -- the OKX archive -- has
no single replay file and is refused, and so is any event the formats cannot express, such as a trade with no aggressor
side, because a hole in a file reads back as a book that is quietly wrong.

**The session snapshot.** `--snapshot-out` writes the account, every position with its entry price and riding fee, the
last midpoint per symbol, the orders the ledger holds, the clock and the next order id; `--snapshot-in` restores the
account, asks the venue about every order the snapshot listed (a live one is cancelled, a forgotten one is counted), and
replays its file from the first line while holding its own orders until the snapshot's clock. **The strategy is not
restored**: the new process starts with the account and no memory of its own quotes, which the first fill after a resume
reports as `strategy_position_mismatches` instead of hiding. `--snapshot-in` refuses `--order-gateway`, whose table is
client state a resumed process does not have.

**Continuous replay (`--continuous-replay`, research-only, default off).** A seat's day is often replayed as segments
-- on 12-23 c2A 07:36-17:04Z and c2B 17:04-24:00Z -- with one process per segment and a flat start each, which is what
the recorded window mode defines and what the parity protocol compares. `--continuous-replay` replays such a schedule
as one session: an internal `standby` gap is a pause. The run start and the first `active` window are still a cold
start; every later boundary carries the carried position and its volume-weighted entry, the aging clocks and activity
budget, and the strategy's view/quote state (`q_samples`, volatility/jump/depth/ML state, the latches,
`last_fair_price_`, `last_placed_*`), while `standby` still pulls the resting quotes and the feed-end `--close-out` /
`--settle-residual` still closes out. The account, the working-order ledger and the order-id sequence carry in both
modes, because no regime boundary resets them; the difference is the view state and the boundary close-out. The flag
is refused on `ws` and with `--live-orders` and needs `--schedule`; off, a boundary resets and closes out exactly as
before.

**The `[I1]` quote reference (`--log-fair-ref`, log-only, default off).** `[I1]`'s `price` is the mid, while the quote
target arithmetic reads the signal's fair reference (`mid + depth_imbalance x 2 ticks` for the depth head).
`--log-fair-ref` appends `fair_ref` (price), `fair_shift_ticks` (`(fair_ref - price)/tick_size`, signed venue ticks)
and `fair_imb` (the signed `(bid-ask)/(bid+ask)` depth imbalance of the configured levels, or the wall gate's credible
one), so a live-vs-replay diff can compare the reference each side actually quoted on. The fields are additive; the
flag changes no decision and no recorded line while off.

> On a live venue the question is `GET /api/v5/trade/orders-pending` through the relay, so the order leg needs
> `--order-rest`; a venue that cannot answer refuses the resume instead of assuming the orders are gone. The live page
> has the rule and the `[RESUME]` line it prints.

**The account's opening balance.** `--starting-cash=USD` sets the portfolio's opening cash, the exposure ceiling
`[EXECUTION]` reports, and the number a live run's venue-equity `[RECON]` compares the venue against -- at the start
and again at the end. The default 1000 is the replay account. A funded demo account is why the flag exists: measured
2026-11-17, its `totalEq` was 80,031.54 but its **USDT equity** was 4,981.77 -- the rest is 1 BTC and 100 OKB in spot
-- so the flag takes the USDT equity, not the total. A flat account opened at `--starting-cash=4981.77` printed
`at=start venue_equity_usd=4981.77 ledger_equity_usd=4981.77 equity_break_usd=0.004472 status=ok`. A venue that holds a
position the ledger did not open is a break, not a tolerance to widen -- a flat account or a `--snapshot-in` is the
clean start. A resumed run takes its opening cash from the snapshot instead, so `--snapshot-in` wins over the flag; the
start line then marks the restored positions at the snapshot's own prices.

**`--starting-cash=venue` reads the number off the account.** An account that its own tests trade has a balance that
moves, and this flag is not only the opening balance: it is the exposure ceiling (`[EXECUTION] starting_cash_usd`) and
the baseline `--kill-switch-loss-usd` latches against, so a figure copied into a live file stops describing the account
within a day. `venue` sends the equity query before anything is quoted and opens the ledger at the answer; a venue that
does not answer, or answers a non-positive number, refuses the start rather than defaulting. What it costs is stated:
the at-start `[RECON]` compares the venue with itself, so it is `ok` by construction, and the line above it says so
(`[RECON] baseline starting_cash_usd=... source=venue-adopted`). The accounting check is therefore the **at-end** line,
and the deployment's proof is that one, not the start.

**The order leg.** `--record-orders=PREFIX` writes `<prefix>_orders.csv`: one row per submission, per cancel and per
execution report, in the order they happened, with every field a report carries and a price written as the shortest
decimal that parses back to the same double. It is off unless named, which is what every recorded run is, and
`[ORDER-LOG]` prints its path and its three counts so a reader can check the row count against them. A field the format
cannot carry -- a symbol holding a comma -- is refused rather than escaped.

**The book-side queue columns are opt-in and write-only.** `--log-book-queue` (a switch, off by default, live key
`engine.log_queue_book`) needs `--record-orders` and appends five columns after `queue_ahead`, on every row: the
submission, each report (resting, fill, cancel acknowledgement, refusal) and each cancel request. They are computed
from the engine's own L2 view at the order's price and side (`BookQueueState`), the same top-ten ladder the strategy
sees, plus the recorder's own tracked resting orders -- never from a strategy state, and nothing in the strategy,
matcher or accounting reads them. **Units:** the three sizes (`queue_ahead_book`, `level_depth_book`, `sweep_book`) are
in the engine's raw units, the same units as `qty` and `queue_ahead` on the same row -- one contract is 1e7 units on
UP/DNA/NES (contract_size 10 x quantity_scale 1e6) and 1e8 on OL -- and are not converted to contracts, so a size of
11,790,000,000 is 1,179 contracts; `queue_share_book` is a ratio and `order_age_book` is milliseconds. The formulas:

| column | meaning |
|---|---|
| `queue_ahead_book` | displayed size (engine units) at our price and side in the latest L2 view, minus our own tracked resting size at that level (an upper bound on the external size ahead: the displayed level also holds orders behind us; `0` when the view has already dropped our own order) |
| `queue_share_book` | our resting size at the level / (that size + `queue_ahead_book`) = our size / level depth once the level includes it, written to six decimal places; empty when no view has been seen |
| `level_depth_book` | the displayed size (engine units) at our price and side in the latest view; `0` when the view shows no level there (a price outside the ten visible levels reads zero, which is what the view showed) |
| `sweep_book` | cumulative public volume (engine units) that hit our side at our price since the submission (a sell print hits bids, a buy print hits asks, an unknown aggressor is counted on both); on a fill row the fill's own quantity is added only for the part the observed trade feed has not already counted at that millisecond |
| `order_age_book` | milliseconds from the submission row's `local_us` to this row's `local_us` (`0` on the submission; empty for a cancel of an order this recorder never saw) |

At the submission the queue is the displayed depth before the order arrives, our size is the new order plus any of ours
already at the level; at a fill, cancel request or cancel acknowledgement, our size is our tracked resting size at the
level including the order before the event. In a **replay** the ladder is the recorded session's book and does not
contain this run's own simulated orders, so the own-size subtraction is right for the live feed (the venue's
aggregated book shows our resting orders) and **understates `queue_ahead_book` (and overstates the share) in a replay**;
the columns are aimed at the live record and a replay's values are diagnostic.

**The sweep's alignment rule.** `sweep_book` is anchored on the public trade feed's own millisecond, while a fill
row is written when the venue's report arrives; the G0 calibration measured the live fill timestamp leading the public
capture print by a median **394 ms**, so at the report row the observed trade feed usually does not yet hold the fill's
own print. The fill row then writes observed-since-submission **plus the fill's quantity** (never less than its own
print); a public print that arrives later in another millisecond is counted in the observed cumulative from that point,
so a later cancel row can count the fill print in addition to the fill row's fallback -- overstated by at most the fill
quantity -- and the fill row is the better estimate of the fill's immediate sweep. External volume printed in the
fill's neighbourhood but delivered after the report is counted on later rows, not on the fill row. A cell the state cannot answer is written empty and read as zero (the same
rule `mid` follows); an L2 view that has not arrived yet leaves the book-side cells empty rather than inventing a zero
depth. **Off, the header and every row are byte for byte what they were before the columns existed** and no replay
changes; the reader accepts either header and ignores the five fields when it replays a recording. The G0 calibration
(2026-12-19 §5) asked for this field set because the live record's `queue_ahead` was empty and the engine's BBO model
understated the book-side queue; the columns close that measurement gap without a strategy flag or a decision change.

**The V1 shadow columns are opt-in, write-only and append after the book-side five.** `--log-shadow-state` (a switch,
off by default, live key `engine.log_shadow_state`, AGENT_TUNABLE) needs `--record-orders` **and** `--log-book-queue`
and appends twelve columns on every row, computed by `ShadowState` (`src/exchange/shadow_state.{h,cpp}`) from the same
L2 views and public trades plus the order recorder's own events. Nothing in the strategy, the matcher or the accounting
reads them; **off, the 19- and 24-column records are byte for byte what they were**, and the reader accepts 19-, 24- or
36-column files (a replay ignores the shadow cells). The columns are the observation layer of
`private/docs/research/okx-v1-shadow-2026-12-19.md`; the live profiles switch it on (log-only, no size/cap/strategy
change), and the first live rows carrying them are the next session start after the deploy and `--ops set-key`:
NES 00:00Z, UP 00:01Z, DNA 06:00Z.

| column | unit | written on | meaning |
|---|---|---|---|
| `queue_ahead_tracked` | engine units | every row | external queue ahead of this order at our price/side: displayed depth minus our own resting at the level on the live feed (a replay ladder carries no synthetic orders, so own is not subtracted there), public trades consume from the front and displayed decreases not explained by trades are removed pro-rata; entry = the value at ACK |
| `queue_share_tracked` | ratio | every row | own resting at the level / (own resting + `queue_ahead_tracked`), six decimals |
| `level_depth_tracked` | engine units | every row | displayed size at our price and side |
| `sweep_tracked` | engine units | every row | public volume that hit our side at our price since submission; on a fill row, the part of the fill the public feed has not counted at that millisecond is added (the same fallback as `sweep_book`) |
| `order_age_tracked` | ms | every row | submission to this row (the writer's local clock) |
| `fv_shadow_bps` | bps | every row | FV shift from mid = microprice deviation + beta*OFI_L5(250 ms); the own-OFI drift beta is **0** in this commit (its 250 ms predictive coefficient is ~0 and sign-unstable across 12-19/12-18; C1's standalone-signal closure stands), so the cell is the Stoikov microprice deviation |
| `sigma_short_shadow_bps` | bps/sqrt(s) | every row | dual-scale sigma: EWMA of 1 s mid log-returns, halflife 30 s, warm after 30 returns; empty until warm |
| `delta_bps_shadow` | bps | every row | delta0 = fee_maker (2) + max(AS5(q), 2.4 ticks * tick_bps) + c*sigma_short*sqrt(0.498), c = 1: the drift term anchors on the p50 250 ms ack RTT, the risk term on the p90 498 ms; empty until sigma is warm |
| `ev_keep_shadow_bps` | bps | cancel-request rows; a re-place submission row | EV of keeping the order: P(fill in 5 s | tracked queue, prior-5 s same-level flow, clip) * (edge - AS_per_fill), AS_per_fill = max(5 s AS(q), 2.4 ticks * tick_bps) + 2 bps fee; the logistic is fitted on the 11-day OKX record (holdout AUC 0.643, Brier skill +0.6%) |
| `ev_new_shadow_bps` | bps | same rows | EV of the same-price tail at a cancel request, or of the replacing order at a re-place submission |
| `eps_shadow_bps` | bps | same rows | the hurdle's epsilon = queue value forgone (EV_keep - EV_same_price_tail) + swap cost (value of fills forgone during the p50 250 ms cancel ack gap) |
| `shadow_decision` | token | same rows | `KEEP`, `CANCEL` or `REPLACE`: what the EV hurdle would have done; the old action is the row kind (a cancel row is the old engine cancelling; a submission within 60 s of a same-side cancel on the next placement batch is the old engine re-placing). On a re-place submission the hurdle's rule is "act if `ev_keep < 0` or `ev_new - ev_keep > eps`", so a negative old `ev_keep` logs `REPLACE` even when the new quote is not better; `KEEP` requires the old `ev_keep >= 0`. Empty elsewhere |

The shadow columns are written by a recording run (`--record-orders`); a recorded-leg replay (`--replay-orders`) cannot carry them -- it is mutually exclusive with `--record-orders` and already replays the engine's own reports -- so a 36-column record comes from a normal replay recording or a live session. The EV cells are written only where a decision can be evaluated: at a cancel request (old action = cancel), and at a
submission that re-places a same-side order from the next placement batch after a cancel (old action = replace); other
rows leave them empty. A sample of the decision mix on the live 12-19 leg (2,623 cancels) is in the V1 report: 74.8%
KEEP / 13.2% REPLACE / 12.0% CANCEL; the 315 CANCEL decisions all had negative EV_keep and none would have filled
within 5 s, while the KEEP counterfactuals filled only 2/1,961 times, which is why the shadow is **measurement-only**
until V1 rows measure the live at-fill queue and fill level. The live 10/50 fill rate is 7.4x below the 20/100
model's absolute P (ranking AUC 0.62); no EV flag acts, and an acting hurdle would have to re-anchor P to the live
level first. **A fill row's at-fill queue is pre-sweep** (a live fill report leads the public print by median 394 ms),
and nothing here reads a depth-consumption drift: the W2 250 ms linear depth coefficient is ~0 and the state is a
p90-window tail candidate, not a mean drift.

**It was not a silent observer, and the defect behind that is fixed.** Measured 2026-11-25, the same day and the same
eight-hour window of `UP-USDT-SWAP` with the same frozen configuration: **123 fills and net -12.22 bps without the flag,
207 fills and net +2.71 with it**, every queue counter at zero in the second. The cause was a wrapper that forwarded
`process_bbo` and not `process_l2_top`: the interface's default for the L2 entry point answers the BBO one, so every L2
update reached the engine as a BBO update and the queue accounting inside `MatchingEngine::process_l2_top` never ran.
`RecordingEngine` now forwards both, plus the six query methods it used to answer from the interface's defaults, and the
same A/B reads **123 fills on both sides** with every queue field equal. A decorator has to hand-forward every virtual,
and a forgotten one changes behaviour silently -- the same failure as the wrapper that forgot `on_queue_activity`, one
layer down -- so `order_recorder_test` now pins the forwards, the L2 entry point included. `data/runtime/trades.csv`
(which every replay already writes) is still the fill record this repository reads, because it holds the fills rather
than the venue's calls; its line counts match the sweep's across all seven days. The file is read back by `RecordedVenue`, which answers from it as an engine
instead of from a venue; `--replay-orders=PREFIX` is the flag that makes it the run's venue, and each recorded report
is released when the replay's own clock passes the timestamp it carries, so the strategy sees a fill where the session
saw it rather than when it asked. A live venue's frames carry no time, so `LiveVenue` stamps each answer with the run's
market clock; what that buys is a file whose `ts` column is a timeline, not a replayable stream -- a `ws` session
through the live adapter is one realization of a wire whose answers arrive between events, and two runs of the same
command have already differed in the orders they placed ([the live page](using/04-live-and-carry.md) measures it). A
replay whose market data ends first releases the rest at the end and counts them in
`flushed`, which is the honest statement that the two inputs were not the same length. Both flags are `l2_replay` and
`ws` only and both are refused on a two-book run, which has two engines; `--replay-orders` is also refused with
`--live-orders` (a replay and a socket are two venues) and with `--record-orders` (a second file of the same answers).

**What a replay cannot answer, and which sessions the round trip is exact for.** `RecordedVenue` has no book, so the six
queue queries -- `queue_ahead_at`, the two `queue_ahead_consumed`, `queue_ahead_levels_cleared` and
`queue_ahead_from_quantity_changes` -- answer zero, which is exactly what a live venue answers. A **live** session is what
this pair was built for: neither side has a book, so both read zero and the reports come back as recorded. That is the
argument rather than a measurement, because the number the record used to carry (`[PNL] net_pnl_usd=0.0071445` on the
200k slice) came from a **simulated** session -- and a recording of one no longer replays: measured 2026-11-25, it refused
at line 37 of the file (order 5, `0.1635` asked against `0.1643` recorded), because the recording run's strategy read the
engine's queue and the replay's has none. The refusal names the file and the line, which is this format's own rule rather
than a gap. What would lift it is recording the queue queries beside the venue's answers; nothing needs that today,
because fills are measured from `data/runtime/trades.csv` and the order leg exists to make a live session checkable.

**The live order leg.** `--live-orders --venue-endpoint=HOST:PORT --venue-max-orders=N` replaces the in-process matcher
with `LiveVenue` over `TcpVenueTransport`, so the venue is the relay's order channel rather than a simulation; the run
prints `[VENUE]` with the frames sent, the frames received and the reports decoded. The three flags are required
together -- an endpoint without the opt-in reaches nothing, and a live leg with no cap of its own is the case ADR 0005
decision 4 forbids -- and both are refused outside `l2_replay` and `ws`, and on a two-book run. `--venue-orders-per-second=N`
adds a rate beside the session cap: the cap counts the orders a whole run sends, which a maker that replaces its quotes
spends in seconds, so the rest of the session is refused -- 383 quotes and 362 refusals against a twenty-order cap in
one 60 s demo run -- while a rate bounds how fast the risk accumulates without ending the quoting, and a close is exempt
from both. The session cap is also a latch: when `orders_sent` reaches `--venue-max-orders` the adapter sets
`session_cap_reached` (and counts the cap refusals apart as `cap_refused`), the pipeline stops before building or
recording another opening order, the strategy is held silent, the position is held and the heartbeat reads
`state=adapter_cap`; only a restart re-arms the budget, and a scheduled STANDBY close-out still runs because a
reduce-only close is exempt. `--venue-max-notional=USD`
adds the cap a reader can price: one order's notional, computed with `fill_notional_usd`, the same helper the ledger
books with, so the number refused is the number the accounting would have recorded. What the venue echoes back is only
an order id, so the adapter stamps the owner and the side from the order it sent: a report with no owner is a fill that
was reported and never booked, and the report's default side is Buy, which would turn every sell fill into a buy. A
fill's fee is the venue's own: the `FILL` frame's fifth field is what the venue charged on that fill, read from its
`fillFee` and negated into the engine's sign, because the venue writes a charge as a negative number. Before that field
existed every live fill arrived with `fee = 0`, and a live run's `[PNL]` was gross of a fee the venue had already taken.
The role is the venue's too when it reports one: OKX's `execType` (`M` rested, `T` took) rides as a sixth field, and a
fill the venue reports no fee for states a zero to keep the position. Without it the adapter's rule books the fill -- a
Gtc order rests, so it is a maker -- which is what every live number before the field was carried was booked under. A
venue that declines an add-liquidity-only quote ends the order as `CANCELED <id> post_only` **when no cancel for it left
this client**, so `post_only_cancels` counts the venue's refusal; a refusal at placement arrives as a rejected order
instead. The witness is the cancel we sent, not the order's type: until 2026-11-30 the relay labelled *every* cancel of a
post-only order `post_only`, so our own re-quoting was counted as the venue's answer (the live window of 2026-11-29 read
682 of them in 738 orders, of which 679 cancels were the strategy's own).
`tests/live_venue_test` pins those fields, the optional fee and the notional bound, and a run against the relay's
simulated venue reconciles (`[RECON] status=ok`, no quantity break) -- by hand, not yet in the gate; the same run
against the demo venue's own feed fills and reconciles, and ADR 0005 quotes it.

**The feed thread.** `--feed-thread` reads on its own thread and hands each event to the strategy thread over a bounded
ring, reporting the hand-off as `[LATENCY]`: the ring wait, the processing, and the total, each as mean, p50, p99 and max,
with the deepest the ring got and how often the feed found it full. Two ways to misread it: the figures are microseconds,
so a mean below one prints as `0`, and an *unpaced* replay reads faster than the strategy works, so the wait column is
backpressure rather than the hand-off -- `ring_depth_max` one above the capacity says so, and the paced run is the one
that measures the hand-off. A full ring is backpressure, never a lost event. `--profile-stages` works on this path with
one block per thread; it is refused with `--feed-thread` on a two-book run, where one profiler would be written by two
pipelines as well as the feed.

**The paper broker and its faults.** `--paper-broker` puts a broker between the strategy and the engine -- a layer a live
path has and a replay does not -- and with no fault configured it forwards every call and every report, which the gate
asserts by comparing a brokered run with the same run without it. The faults are counts of orders or fills rather than drawn probabilities, so a faulted run is reproducible
from its command line alone. `--broker-reject-every=N` refuses every Nth order and counts each refusal,
because a refusal emits no report — the same reason the engine carries a reject count for the pipeline to
watch across a submission. `--broker-partial-every=N` delivers every Nth of the strategy's fills as two
prints with the fee split the same way, so the position and the fee are what one print would have been and
only the report count changes: on the 200k slice with `--order-size=10` it split three fills, the run
reported six trade reports for the same three executions, and the reconciliation stayed `status=ok` with a
fee difference in the last bits only. `--broker-drop-every=N` withholds every Nth fill from the strategy
while the venue's statement still records it executed. And `--broker-outage-after=N` with
`--broker-outage-holds=M` takes the venue away once N orders have been accepted, holds the next M, and
delivers them in submission order when the order after them arrives; a hold of zero is a venue that never
comes back. A fault flag without `--paper-broker` is refused rather than ignored, because a fault
the run cannot show would leave a faulted session looking exactly like a clean one.

**The order gateway.** `--order-gateway` puts the client's side of the order path outside the broker: it keeps a table of
orders from submission to answer and reports `[GATEWAY]`. `--gateway-ack-timeout-us=N` counts an order the venue has not said anything about within
N microseconds of market time, and `--gateway-retry-timeouts` sends it again under the same id. The venue
already refuses a duplicate id, so the second copy is a refusal rather than a fill: on the 200k slice with
each order held for 100 ms and a timeout of 50 ms, the gateway timed out and re-sent all six orders, the
engine refused six duplicates on stderr, and the run's trades, P&L, fees and inventory were exactly those
of the same run with the latency and no retry. A cancel for an order that has already finished is counted
in `cancels_after_fill` instead of being sent to a venue with nothing to cancel. With every knob at zero
the gateway forwards every call and every report, and a run with it reports the numbers of the same run
without it.

**The regime schedule.** `--schedule=` is the seat's regime table: `<start>-<stop>,<mode>,<clip>,<cap>,<spread>,<skew>` rows joined by `;`, a tiling of the UTC day from 00:00 to 24:00 with no gap or overlap, each row one of `active`, `reduce_only`, `wind_down` or `standby` and carrying the engine's own units for the size pair. `tools/live/live_config.py` serializes a seat's `schedule:` block into this one argument and validates the tiling where the file is read. A row's sixth field is the A-S skew: validation refuses a non-zero row skew without `--as-skew-steady` or a later finite clock (D2), and `live_config --check` refuses a live profile whose row skew has no `as_skew_steady: true` (the finite clock is replay-CLI only). **The runtime state file.** `--runtime-json=PATH` is where a live session writes its state for the health check: the regime and its parameters, the position, the schedule hash and row count, the next boundary, the last transition and the halted latch, plus the adapter cap latch and order-budget counters (`adapter_cap`, `orders_sent`, `max_orders`, `refused_by_adapter`, `refused_delta`, `risk_paused`, `kill_switch`), the adapter rate counter and allowance windows (`venue_rate_limited`, `venue_rate_limited_delta`, `venue_orders_per_second`, `risk_orders_per_second`, `risk_order_burst`) that the daily report's standby-close stamp reads, and the strategy counters (`jump_pauses`, `advance_skips`) that the guard and health read, atomically rewritten at the heartbeat and every transition. The unit names the path; the seat's trading configuration does not carry it.

**The SIGHUP hot reload (Phase 2).** `live_config.py --write-reload` writes a v2 complete snapshot (`version=2`, an
envelope of `at/source/intent/owner_go/apply`, `config_hash` over the canonical payload and `schedule_hash`, the hot
key set and the `schedule` table); `deploy/reload_config.sh` writes it and sends `kill -HUP` to the seat's `MainPID`
(the unit's `ExecReload` and `--ops reload-config` are the same body, the latter carrying `--owner-go`/`--mode`). The
engine's handler validates the whole file without trusting the reader (structure, version, envelope, hashes, rows,
`refresh_price_bps` xor `refresh_price_ticks`, USD-cap linkage, `K`/`inventory_limit`, stale `at`, cannot-disable an
armed limit, upsize needs `owner_go` + `source=operator`, wall against the current mark), logs one
`[CONFIG_RELOAD] at=... status=applied|refused|nochange ...` cut-over line, and applies at the heartbeat safe point:
**arm the drain gate before swapping** the strategy/pipeline/schedule, then atomically rewrite `runtime-<seat>.json`
with the effective `target_notional_usd`/`usd_cap_k`/`kill_switch_loss_usd`/`max_exposure_usd`/refresh/skew/`mode`/
`drain`/`config_hash`/`config_version`/`last_reload_utc`/`reload_refusals` fields. A reload never closes out
(`from_reload` reuses Phase 1's suppression; a standby row with `apply=now` swaps the regime and pulls quotes, no
`[WIND-DOWN]`; `mode=standby` is refused), never clears HALTED, the kill latch, the dirty lock or the adapter cap, and
never re-arms an order budget. `mode=drain` arms the same never-flip invariant as the Phase 1 clamp and
`exits_only` latch -- reducing side only, total committed closing quantity at or below `|q|`, no sign flip; a derived
over-cap/over-exposure condition is re-evaluated every view, while an explicit drain persists until a newer snapshot
says `active` or `schedule`. The reader's restart-required diff compares the new yaml with the rendered yaml saved
beside the sidecar; the first `--write-reload` after a deploy has no baseline, so run a no-op reload to seed it. When
that baseline predates the running engine process (a seat-start/restart loaded a new rendered yaml), the reload script
compares against the startup config instead (the oldest `live-<seat>.yaml.<stamp>` backup newer than the process, or
the unchanged live yaml), and the reader still refuses a restart-required key that really differs from it. A v1
schedule-only sidecar (the control-plane patrol) keeps its old path.

**The adopted start (Phase 3).** `--starting-position=venue-adopted` (with `--live-orders` and `--starting-cash=venue`)
replaces the flat open: before any quote the engine probes `PENDING_INST` read-only, cancels only this instrument's
pending ids in bounded rounds (two rounds without progress refuse), confirms pending 0, reads `POSITION_FULL` until two
readings agree on units, convention and coin (re-checking pending after each), reads the opening `EQUITY`, checks the
bound (`|q| contracts <= L0_ct(mark)` under the USD cap, <= schedule-row/inventory cap otherwise; `exposure <=
max_exposure_usd`), and adopts the position at the opening venue equity and the adoption mark with `entry_fees = 0`,
seeding the strategy's average entry, episode mid and aging/hold clocks at the adoption moment. Unknown position, pending,
mark (a mark is accepted only when fresh: the row's `markPx` with a fresh `uTime`, or the public mark-price with a fresh
`ts` within 60 s; a stale mark is `unavailable`), equity or unit convention refuses before a quote; an over-bound position
refuses by default, and
`--adopt-over-cap=drain` adopts it closing-side only through the same clamp/latch. `[START] step=position-adopt ...` and
`[RECON] baseline position_units=... source=venue-adopted at=start ...` are logged (the at-start comparison is a
tautology; the at-end recon is the accounting check), and the runtime JSON carries the adoption markers. The relay's
`PENDING_INST`/`POSITION_FULL` frames are pure additions: the old `PENDING`/`EQUITY`/`POSITION` answers and the flat
start path are unchanged.

**The state machine that switches on the table is the Phase 5a engine increment**: the table parses and validates today, and a run refuses the flag by name rather than accepting a table it would quote the base parameters through.

## Stale market data (`--stale-data-timeout-ms`)

`--stale-data-timeout-ms=N` is a **live WebSocket** safety guard, distinct from the strategy's `max_quote_age`
(a quote-refresh age in market views) and from `last_event_ts_` (the venue's own event timestamp). It measures the
silence on the **local monotonic clock at the consumer**: the moment a market event reached the loop, not the time
the venue stamped on it. It is a CLI flag only -- no profile or registry key carries it.

| setting | effect |
|---|---|
| default `15000` | pause and cancel after 15,000 ms without a market event |
| `0` | disabled; no `[STALE_DATA]` line is printed |
| explicit flag on `l2_replay` / legacy `replay` | refused by name (like `--idle-wait-us`) rather than ignored; the default is inert on a replay |

On the first idle tick at or after the timeout (the live feed ticks the session every 100 ms when the stream is
empty), the session:

1. cancels every order it still believes is working (`working_order_ids()` then `cancel_orders()`), logs
   `[STALE_DATA] event=trigger gap_ms=<silence> timeout_ms=<N> working_before=<K> cancelled=<C>`, and marks itself
   paused;
2. while paused does not quote: no new market view arrives from a silent socket, and a boundary into an **active**
   row is applied without injecting the synthetic boundary view during the pause, so the strategy cannot re-quote
   from the stale book. Close-out, reduce-only, wind-down and standby boundaries keep their own behaviour. A
   while-paused idle tick re-cancels a working order only in the ordinary active state (not under the kill latch,
   a stop's close-out, HALTED, adopted drain or a closing-only regime) and logs
   `[STALE_DATA] event=re-cancel gap_ms=<silence> working_before=<K> cancelled=<C>` only when it actually sent a
   cancel;
3. on the next market event logs `[STALE_DATA] event=recovered gap_ms=<silence> paused_ms=<pause>` and clears the
   pause. The cancelled orders emptied the strategy's working set, and the maker builds both sides again when its
   working set is empty, so the first fresh view after the gap re-quotes. A later silence of the same length
   triggers again.

The trigger pulls every order in the working set, including a resting reduce-only closing quote if the seat was in
`reduce_only` or `wind_down` at that instant: the ledger's working set carries no reduce-only flag to filter on, and
a stale resting quote is pulled before it can be classified. A close-out or kill-switch reduce-only order that
appears **after** the trigger is not touched by the guard (the paused re-cancel skips the kill latch and
closing-only regimes), and the shutdown path is untouched: the guard runs after the stop machine's finished check.
The guard never sends a flatten or close order, so the **position is preserved**; on a `close_out_on_stop=false`
stop or a `venue-adopted` start it pulls only the session's working quotes and leaves the position, the close-out
and the adoption markers to their own paths. One line is printed per event; none is printed when the flag is `0`
or on a replay.

## The Phase-0 iteration policy: I1/I2/I3 (default off)

`private/docs/research/okx-iteration-plan-2026-12-19.md` pins the iteration queue; Phase 0 builds its first three items as
flag-gated modules on top of the V1 `ShadowState` (`src/exchange/iteration_policy.h` holds the arithmetic,
`src/strategy/maker/l2_market_maker_base.h` applies it in `update_iteration`/`quote_active`). Every flag defaults off
and no profile carries one, so the off path is the old quoting path; the engine still builds its internal shadow L1
state when a policy flag is on, and the order record keeps its 19/24/36-column shape according to the log flags.
`--replay-orders` refuses the policy flags: a recorded-leg replay replays recorded orders, so the policy would have
nothing to act on. The `[I1]`/`[I2]`/`[I3]` lines on stdout are the observation interface (no new order-record columns).

| item | flags (defaults) | formula and units |
|---|---|---|
| **I1** size | `--target-notional-usd` (0 = off) | `contracts = round(USD / (P * contract_size))`, P = reference mid `0.5*(bid+ask)`, `contract_size` = ctVal in tokens (UP/DNA/NES 10), clipped to the instrument lot and minimum; engine units = contracts x `contract_size * quantity_scale` (1e7 on UP) |
| **I1** merged own-share cap + room lock (owner P1) | `--own-share-cap` (0 = off), `--q-med-window-sec` (60; needs the cap) | on the target-notional path, per side `clip = min(target_ct, floor_lot(S_MAX * q_med), room)`; `q_med` = per-side rolling median of the queue ahead at the candidate tick-grid quote price over the trailing W seconds (warm at >= 3 samples and W/2 seconds, else the instantaneous q; q_med = 0 -> share cap inactive; `floor_lot(S_MAX*q_med)` below the venue minimum suppresses the side); `room = floor_lot(L0 - |position| - Sum(same-side working/pending order qty))` on the adding side only (long/flat: buy, short/flat: sell); working/pending is every order in the working set on that side from submit before the ack through the terminal report, reduced by partial fills, the room is split across the orders the view sends per adding side (1 primary + `--extra-layers`), per-order room = floor(room / orders_per_side), so the total new add stays <= the room and `|position| + same-side working + new clip <= L0` holds across fills/cancels/reduces and max inventory cannot exceed L0; reducing/exit never locked; room below the venue minimum suppresses the adding side; zero clips are authoritative in a size mode; the hard cap and I3 still apply; `[I1]` adds `own_share_cap`, `q_med_window_sec`, `clip_target_ct`, `clip_bid_ct`, `clip_ask_ct`, `q_med_bid_ct`, `q_med_ask_ct`, `q_med_samples_bid/ask`, `q_med_fallback`, `room_bid_ct`, `room_ask_ct` (total room after netting working), `working_bid_ct`, `working_ask_ct`, `orders_per_side`, `share_bound`, `room_bound` (bitmask 1 bid / 2 ask) |
| **I1** spread | `--delta0-spread` (off) | `delta0 = 2 + E[AS] + c*sigma_short*sqrt(0.498)` bps, `E[AS] = max(17.583, AS5(q), 2.4*tick_bps)`, `AS5(q) = 17.583 - 7.746*exp(-q/13.06)`; `tick_bps = tick_size/P*1e4`; `delta0_ticks = max(1, floor(delta0/tick_bps + 0.5))`; c=1; `sigma_short` bps/sqrt(s) from the shadow; fallback to the configured base spread while sigma warms (30 s) |
| **I2** L5 guard | `--l5-guard` (off), `--l5-margin-bps` (0), `--l5-capture-ticks` (3.0) | `EV = capture_ticks*tick_bps - 2 - E[AS]`; per view silent while `EV <= margin` (margin 0: EV <= 0, restore at EV > 0); silent = no adds, reducing side kept, flat dark, add-side resting quotes cancelled |
| **I3** budget | `--dyn-budget` (off), `--dyn-budget-vol-ref-bps` (25.94), `--dyn-budget-lo` (0.25), `--dyn-budget-hi` (2.0) | `rv15 = sqrt(mean of squared 1 s mid log returns over the trailing 900 s))*1e4*sqrt(60)` bps/sqrt(min), 15-min warm-up; `s = clip(sigma_ref/rv15, lo, hi)`; `L_eff = min(L0, round(L0*s))` (L0 = inventory cap), `C_eff = min(C0, round(C0*s))` (C0 = the seat's dyn-off skew comfort: `skew_limit` when set, else the inventory cap — UP 50, NES 50, DNA 147); `z = q/C_eff`; clip unchanged; only tightens (at s >= 1 C_eff = C0); s=1 until rv15 warms |
| **I3** Line-C condition arms (replay-only) | `--dyn-budget-activate=always\|inventory` (always), `--dyn-budget-activate-inv-frac` (0.5), `--dyn-budget-keep-skew-at-l0` (off) | Defaults are the always-on behaviour. `inventory`: active only when `rv15 > sigma_ref` AND `|position|/L0 >= inv_frac` (L0 = inventory cap, position the signed inventory; boundary is `>=`), else `s = 1` (`L_eff = L0`, `C_eff = C0`); `keep-skew`: `C_eff = C0` while only `L_eff` scales (UP z = q/50). Refused outside `l2_replay`, inert without `--dyn-budget`, not live keys. `[I3]` adds `active=0|1`, `keep_skew=0|1`, `inv_frac`, `q_over_l0` |
| **I1** skew curve (replay-only, owner P1) | `--skew-curve=linear\|convex\|stepped` (linear), `--skew-power=P` (2.0; convex, P >= 1), `--skew-knee-frac=K` (0.5; stepped, K in [0,1)) | `f(u)` replaces `u = position/comfort` (it shapes both the proportional and the A-S term; use `--linear-skew-off` to isolate A-S) (`C_eff` under I3) in the inventory shift (`f(u)*half_width`, and the A-S term when on): convex `sign(u)*|u|^P`, stepped `sign(u)*max(0,|u|-K)/(1-K)`; linear `u` = the recorded arithmetic. Tier/neutral-band gates read raw `u`. Refused outside an l2 maker, outside `l2_replay`, with `--live-orders` and in `--replay-orders`; not a live key, no schema row, no profile. `[I1]` adds `inv_ratio`, `skew_ratio`, `skew_curve`, `skew_power`, `skew_knee_frac` |

**Owner P0/P1 (2026-12-20): own-share sizing, the L0 axiom and the merged P1 rule.** The two per-coin size hardcodes
are being retired. (i) The v1 standalone own-share mode (target-own-share with a $50 USD ceiling, retired) was
measured in P0, its 0.84% arm failed the pre-registered digestibility bars (`okx-p0-upper-bound-2026-12-20.md`), and the
owner retired the mode: own-share sizing is now the merged P1 rule on the target-notional path — `clip = min(target,
S_MAX*q_med, L0-|position|-same-side working/pending)` with the per-side rolling-median queue `q_med` and the
adding-side room lock netting the working/pending orders, no second size mode (§ the I1 row above). (ii) The inventory cap's derivation is `L0 = min(L_capital, L_liquidity)` with
`L_capital = floor(MaxLoss_USD / (z*sqrt(T_unwind)*sigma_base*ctVal*P))` (the tail multiple `z` and the passive-fill
share on `L_liquidity = floor(lambda_natural*T_unwind*share_passive)` are v2) — a proposal from the tracked derivation
tool `tools/study/p0_l0_axiom.py` (default z=3, MaxLoss $1.00, T_unwind 15 min, passive share 15%: UP 69, DNA 29,
NES 9; live L0 stays 50). The current per-seat literals (UP 50, DNA 147, NES 19) are not changed by this page or by the
tool. The UP capacity ladder and its frozen bars are feature-draft's `okx-p0-p1-bound-2026-12-20.md`; the flags are
default off, `OWNER_ONLY` and not live-tunable, and no profile carries them (owner-signed live steps only).

**Line-C (owner round 10).** Feature-draft's I3 on/off comparison (`okx-i3-pnl-compare-2026-12-20.md`) found the
always-on budget a loser on the old 31 days (settled net −73%, worst day and max DD worse, no volume cut; the loss is
capture on the reducing side plus the inventory-carry path, worst in choppy high-vol and shallow inventory) and the
pre-registered rule returned "change the condition". The three replay-only flags above implement the two candidate
conditions so they can be measured on the same engine (`--dyn-budget-activate=inventory` at 0.5/0.8, and
`--dyn-budget-keep-skew-at-l0`); their defaults reproduce the always-on behaviour exactly. They are not live keys
(`config/params_schema.yaml` and `param_registry.json` are unchanged) and are refused outside an `l2_replay`; no
profile carries them. The canonical spelling is lowercase `--dyn-budget-keep-skew-at-l0`; the parser also accepts the
capitalised `--dyn-budget-keep-skew-at-L0` alias. The gated result is in `okx-i3-gated-2026-12-20.md` (feature-draft).

**Caliber note.** The I3 rv15 here is the RMS of 1 s mid log returns over 900 s; the profile's cut-grid rv15 (p50 25.94)
is a different estimator (this one's 31-day clock p50 is about 27.5 and its live order-time p50 about 40.3, against
34.95 on the profile's grid). `sigma_ref = 25.94` is kept as pinned; the estimator and the reference are the Phase-1
lock, and both curves are reported in `private/docs/research/okx-iteration-phase0-2026-12-19.md`. I1's risk term stays
on `sigma_short` (30 s EWMA, bps/sqrt(s)) as before.

**Chain 1 (USD-ized cap, live key `engine.usd_cap_k`).** `--usd-cap-k=K` replaces the contract cap with
`L_max,USD = K*N0` (`N0 = --target-notional-usd`) and recomputes `L0_ct(P) = max(1, floor(K*N0/(P*ctVal)))` from the
view's reference mid on every view, so a fixed `K` keeps a clip at `1/K` of the cap across price/tick regimes where a
fixed contract cap did not (at `K=4`: old75 mid 0.1919 -> 8 ct instead of 50; 7w mid 0.0772 -> 22 ct; 0.034-frame mid
0.036 -> 47 ct; `K=8` and `K=12` give 95 and 143 ct there). It feeds that one `L0_eff` to every `risk_limit()`
consumer (hard cap, clip taper `u`, room lock, the other `|position|/L0` gates) and to the A-S comfort (unless
`--skew-limit` names a separate comfort), turns the I1 room lock on even without `--own-share-cap` so a fixed mid
cannot carry `|position|` past `L0_ct(P)`, and links the session envelope as `kill_switch_loss_usd = s*K*N0` and
`max_exposure_usd = e*K*N0`, with **per-profile s/e live keys** since `research/up-live-keys`
(`engine.usd_cap_stop_mult`, `engine.usd_cap_exposure_mult`; defaults `s = 32/17.20 = 1.860465`, `e = 132.8/17.20 =
7.720930`, the frozen 1x `K=4` ratios, bit-identical when absent). The anchor is `K=4, N0=4.30` -> `L_max,USD =
$17.20`, `L0_ct = 50 ct` at `P=0.0344`, stop `$32.00` and exposure `$132.80`; a native profile sets its own s/e, e.g.
`s=0.5, e=1.5` at `K=12, N0=4.30` -> stop `$25.80`, exposure `$77.40`. The cap is floored to whole contracts and a
`1e-9` epsilon only absorbs binary rounding at the exact boundary. Since `ops/up-live-usd-cap` the cap is a live key
(`engine.usd_cap_k`): accepted on `l2_replay`, `ws` and `--live-orders`; the live reader omits `--inventory-limit` and
emits the linked `--kill-switch-loss-usd`/`--max-exposure-usd` and the profile's `--usd-cap-stop-mult`/
`--usd-cap-exposure-mult` (the limits accepted iff equal to s*K*N0/e*K*N0 within 0.01, else refused naming both and
s/e; absent on the CLI they are derived); `deploy/seat_ready.py`/`check_health.sh`, `tools/gate/check_params.py` and
`live_config.validate` all read the profile's s/e (defaulting to the 1x anchor when absent).
An explicit CLI `--inventory-limit` is still refused as an ambiguous pairing. Off by default, the contract cap and
every recorded run are bit-identical. The unit test pins the formula at the anchor and the three regimes, the linked
stop/exposure (derived, explicit-equal/mismatch and native s/e), the cap-enforcement loop, the A-S comfort and the
parser refusals.

**A1 v3.1 size-skew (Chain 3; live keys `engine.clip_taper_p`, `engine.aging_add_stop_s`,
`engine.aging_add_stop_mode`).** On the Chain 1 normalized-`u` base (`u = |q|*P*ctVal/(K*N0) =
|position|/L0_ct(P)`), the size-skew arms are the same formula with two age rules: **SK1** (stack) is existing flags
only — `--clip-taper-p=2` (M2a taper `m=(1-u)^2` on every add) plus `--aging-add-stop-s=600` (binary adding-side
silence at age>=600) on `--usd-cap-k=K`; **SK2** (soft-age substitute) is `--clip-taper-p=2 --aging-add-stop-s=600
--aging-add-stop-mode=soft` on `--usd-cap-k=K`: at age<600 `m=1` (no taper), at age>=600 the adding side is **not**
silenced but tapered by `m=clamp((1-u)^2, m_floor, 1)`, and the closing side stays full. `m_floor =
min_order_quantity/base_clip` is the engine min-lot ratio (0.083 at the 0.034 12-ct clip; 0.50 at the old75 2-ct
clip), enforced by the existing lot floor + minimum clamp, so the floor is one lot and never above the untapered clip;
no new constant. SK1 and SK2 are read at K=12 and K=8 on the normalized-u basis; SK3/flow stays cut. Since
`ops/up-live-usd-cap` all three keys are live keys (`--aging-add-stop-mode` defaults to `hard` = the existing silence;
`--aging-add-stop-s`/`--clip-taper-p` default 0 = off; 0/`hard` are not emitted by the reader so a defaults-writing
profile gives the same argv as one that omits them); `soft` requires S>0 and P>0 in both the parser and the reader, an
unknown mode is refused by name, and the SK1/SK2 soft-age work is a live-enablement of the replay formula (owner picks
K*/N0; A1 go-live per the A1 report).

**NES-native clocks, activity clock, ∫u dt budget and tick-scaled A-S skew (live keys since `research/up-live-keys`).**
The UP final-switch candidates are installable from a profile on the same basis as the A1 keys and the Chain 1 live set; all default
off/neutral and every recorded run is bit-identical when absent. **Aging clocks:** `--aging-add-stop-clock=wall|activity`
(activity scales the aging clock by the turnover rate), `--aging-add-stop-tick-scale=linear|sqrt` (distance-scaled
threshold `tau* = min(--aging-add-stop-max-s, --aging-add-stop-s * f(max(1, d_actual/--quote-distance-bps)))`, needing
`--quote-distance-bps>0`), `--aging-add-stop-max-s=1800` (threshold cap, must exceed the 60 s diffusion floor and be at
least `--aging-add-stop-s` when tick-scale is on). **Turnover clock:** `--aging-activity-short-s=60`,
`--aging-activity-median-s=900`, `--aging-activity-lo=0.25`, `--aging-activity-hi=4.0` — short-window traded notional
over the rolling median of short-window buckets, `r = clamp(short/median, lo, hi)`; a dead book runs at `lo`, a burst
with no median yet at `hi`; fast book -> brake sooner, dead book -> later. **Position-time budget:**
`--aging-budget-u-s=B_u` (0 = off; `b = ∫ u d(clock)`, `u = clamp(|position|/risk_limit(), 0, 1)`; anchor = last
reduction else open; flat resets; at `b >= B_u` the adding side is hard-sealed until the anchor resets; closing side
unchanged), `--aging-budget-taper-p=2.0` (`m = max(m_min, 1-(b/B_u)^p)` while `b < B_u`), `--aging-budget-taper-min=0`
(a **contracts** floor; 1 = one-contract floor; `m_min = min(1, M/base_clip)`), `--aging-budget-clock=wall|tick|activity`
(tick = `dt/f` with `--aging-budget-tick-scale=linear|sqrt`, needing `--quote-distance-bps>0`; activity = `dt*r`), and
the budget's cap requirement (a profile needs `target_notional_usd`/`inventory_limit`/a schedule row). **Tick-scaled
A-S skew:** `--as-skew-ticks=N` sets the A-S skew to `N * tick_bps` at the reference mid (same clock, vol-scaling,
outward rounding and `--as-skew-inward-round`; needs an A-S clock, e.g. `engine.as_skew_steady: true`; a live profile
cannot set `--as-skew-bps`, whose row-skew equivalent is the schedule row's last field). The engine refuses, and
`live_config.validate`/`seat_ready --linkage` refuse before the window, a missing parent or input (tick-scale/diffusion
without `--quote-distance-bps`, budget parameters without `--aging-budget-u-s`, activity parameters without an activity
clock, tick-scale with `--aging-add-stop-s` unset, max-s below S, etc.). The diffusion threshold
(`--aging-add-stop-diffusion-k`), its clamps (`--aging-add-stop-min-s`/`--aging-add-stop-max-s` for diffusion) and the
adverse-PnL conjunction (`--aging-add-stop-min-adverse-bps`) plus `--aging-add-stop-min-s` remain **replay-only** and
are refused on the live surface.

## Engine-decouple lifecycle metadata and the conflict lint

The registry carries the mechanism's lifecycle beside its classification: `okx_status` is `active` (exercised by a
legal profile, or always-on live infrastructure), `cold` (implemented and switchable but not exercised by a legal
profile) or `deprecated` (kept only for a legacy path); a `cold`/`deprecated` key states `reopen_conditions` (what
would bring it back, or why it is kept), and a conditional key states `applies_when` (its role and precedence). The
schema generator copies those fields into `config/params_schema.yaml`; `check_params --schema` proves them against the
registry. The rendered table below still carries only unit and authority.

**Conflict lint (`live_config.py --conflicts FILE`, `check_params.py --conflicts --profile FILE`, also run by
`live_config --check`).** The rules follow the engine's own precedence and are calibrated so the four legal profiles
(`up_v2_c1`, `up_v2_c2`, `nes_v1`, `nes_v2`/pause6) pass with **zero errors and zero warnings**; what is legal but
inert is an annotation, not a warning.

| pair | verdict | why |
|---|---|---|
| `quote_distance_bps` + `base_spread_ticks` | error | one A distance in two units; the engine refuses the pair |
| `delta0_spread` + `quote_distance_bps` | error | two A rulers; delta0 silently takes precedence |
| `delta0_spread` + `base_spread_ticks` | annotation | legal on NES: `base_spread_ticks` is the cold-start/tiling convention, delta0 takes precedence |
| `inventory_limit` under `usd_cap_k>0` | annotation for `500000000`, error otherwise | the reader omits `--inventory-limit` and `L0_ct(P)` is the cap; `500000000` (50 ct) is the inert placeholder, any other value is a silently ignored cap |
| schedule-row clip/cap under `usd_cap_k>0` | annotation | `L0_ct(P)` and the USD clip override them |
| `max_exposure_usd` | annotation | a declared exposure ceiling (survival bound + session limit), **not** a position cap |
| `reduce_only_exit` without `wind_down_end`+`wind_down_skew_minutes` | annotation | cold/inert without a wind-down clock; legal `nes_v1` carries it (engine warns only); re-open with a clock |
| `inventory_shift_ticks` | error | deprecated: legacy `inventory_aware_l2` only, `active_l2` refuses it; `--set` refuses it by name |
| `pause_ticks_per_second` + `pause_bps_per_second`; two jump rulers; `extra_layers` + `max_depth_ratio`; `own_share_cap` without `target_notional_usd`; `q_med_window_sec` without `own_share_cap`; `depth_ladder_max` without `max_depth_ratio` | error | parser/enforcement refusals the profile would only meet at ExecStart |
| `l5_guard` + the depth-depletion trio; `min_spread_ticks` >= `max_spread_ticks`; `dyn_budget_*` parameters while `dyn_budget` is off | warning | overlapping guards, an empty band, or parameters without their parent |

Cold keys are not broken by this: all mechanics stay compiled and switchable, the legal profiles keep their cold
carriers (`reduce_only_exit` in `nes_v1`; `base_spread_ticks` under delta0), and new-profile guidance is to omit
`inventory_shift_ticks` and not add a cold key without its `reopen_conditions` evidence.

## The live configuration keys, rendered

The live schema's keys, their units and who may change them. `python3 tools/gate/check_params.py --flags-table` prints this table and `--check-document` refuses a page whose rows have drifted from it, so the table is rendered from `config/params_schema.yaml`, whose `unit` and `authority` are copied from `config/param_registry.json`: change the registry and regenerate the schema, not these rows. The live reader (`tools/live/live_config.py`) reads that same schema at run time, so the unit and the authority here are the ones a session's own allowlist enforces.

| key | unit | authority |
|---|---|---|
| engine.adopt_over_cap | mode | OWNER_ONLY |
| engine.advance_debounce_ms | milliseconds | AGENT_TUNABLE |
| engine.aging_activity_hi | ratio | AGENT_TUNABLE |
| engine.aging_activity_lo | ratio | AGENT_TUNABLE |
| engine.aging_activity_median_s | seconds | AGENT_TUNABLE |
| engine.aging_activity_short_s | seconds | AGENT_TUNABLE |
| engine.aging_add_stop_clock | switch | AGENT_TUNABLE |
| engine.aging_add_stop_max_s | seconds | AGENT_TUNABLE |
| engine.aging_add_stop_mode | switch | OWNER_ONLY |
| engine.aging_add_stop_s | seconds | OWNER_ONLY |
| engine.aging_add_stop_tick_scale | switch | AGENT_TUNABLE |
| engine.aging_budget_clock | switch | AGENT_TUNABLE |
| engine.aging_budget_taper_min | contracts | OWNER_ONLY |
| engine.aging_budget_taper_p | ratio | OWNER_ONLY |
| engine.aging_budget_tick_scale | switch | AGENT_TUNABLE |
| engine.aging_budget_u_s | u_seconds | OWNER_ONLY |
| engine.amend_deadband_ticks | ticks | AGENT_TUNABLE |
| engine.amend_on_toxicity | switch | OWNER_ONLY |
| engine.as_skew_inward_round | switch | AGENT_TUNABLE |
| engine.as_skew_steady | switch | AGENT_TUNABLE |
| engine.as_skew_ticks | ticks | AGENT_TUNABLE |
| engine.as_skew_vol_scale_ref | ticks_per_second | AGENT_TUNABLE |
| engine.as_skew_vol_scale_ref_bps | bps_per_second | OWNER_ONLY |
| engine.base_spread_ticks | ticks | OWNER_ONLY |
| engine.clip_taper_p | ratio | OWNER_ONLY |
| engine.close_out | switch | OWNER_ONLY |
| engine.close_out_cross_bps | bps | OWNER_ONLY |
| engine.close_out_on_boundary | switch | OWNER_ONLY |
| engine.close_out_on_stop | switch | OWNER_ONLY |
| engine.delta0_spread | switch | OWNER_ONLY |
| engine.depth_depletion_pct | percent | AGENT_TUNABLE |
| engine.depth_depletion_ticks | ticks | AGENT_TUNABLE |
| engine.depth_depletion_ttl_ms | milliseconds | AGENT_TUNABLE |
| engine.depth_ladder_max | count | AGENT_TUNABLE |
| engine.depth_shift_bps | bps | OWNER_ONLY |
| engine.dyn_budget | switch | OWNER_ONLY |
| engine.dyn_budget_hi | ratio | OWNER_ONLY |
| engine.dyn_budget_lo | ratio | OWNER_ONLY |
| engine.dyn_budget_vol_ref_bps | bps/sqrt(min) | OWNER_ONLY |
| engine.edge_cover_ticks | ticks | AGENT_TUNABLE |
| engine.extra_layers | count | AGENT_TUNABLE |
| engine.fat_finger_bps | bps | OWNER_ONLY |
| engine.flatten_reduce_only | switch | OWNER_ONLY |
| engine.hold_skew_ticks | ticks | AGENT_TUNABLE |
| engine.inventory_limit | contracts | OWNER_ONLY |
| engine.inventory_shift_ticks | ticks | OWNER_ONLY |
| engine.jump_bps | bps | AGENT_TUNABLE |
| engine.jump_bps_per_tick | ratio | AGENT_TUNABLE |
| engine.jump_cooldown_ms | ms | AGENT_TUNABLE |
| engine.jump_directional | switch | AGENT_TUNABLE |
| engine.jump_safe_reprice | switch | AGENT_TUNABLE |
| engine.jump_ticks | ticks | AGENT_TUNABLE |
| engine.jump_window_ms | ms | AGENT_TUNABLE |
| engine.kill_switch_loss_usd | usd | OWNER_ONLY |
| engine.kill_switch_reduce_only | switch | AGENT_TUNABLE |
| engine.l5_capture_ticks | ticks | AGENT_TUNABLE |
| engine.l5_guard | switch | OWNER_ONLY |
| engine.l5_margin_bps | bps | AGENT_TUNABLE |
| engine.layer_step_bps | bps | AGENT_TUNABLE |
| engine.linear_skew_off | switch | OWNER_ONLY |
| engine.live_orders | switch | SYSTEM |
| engine.log_queue_book | switch | AGENT_TUNABLE |
| engine.log_shadow_state | switch | AGENT_TUNABLE |
| engine.markout_cover | switch | AGENT_TUNABLE |
| engine.max_depth_ratio | ratio | AGENT_TUNABLE |
| engine.max_exposure_usd | usd | OWNER_ONLY |
| engine.max_hold_seconds | seconds | AGENT_TUNABLE |
| engine.max_orders_per_second | orders_per_second | OWNER_ONLY |
| engine.max_spread_ticks | ticks | AGENT_TUNABLE |
| engine.min_spread_ticks | ticks | AGENT_TUNABLE |
| engine.onesided_inventory_frac | ratio | OWNER_ONLY |
| engine.order_burst | count | OWNER_ONLY |
| engine.order_size | contracts | OWNER_ONLY |
| engine.own_share_cap | fraction | OWNER_ONLY |
| engine.pause_bps_per_second | bps_per_second | AGENT_TUNABLE |
| engine.pause_ticks_per_second | ticks_per_second | AGENT_TUNABLE |
| engine.post_only | switch | OWNER_ONLY |
| engine.q_med_window_sec | seconds | OWNER_ONLY |
| engine.quantity_scale | units_per_coin | OWNER_ONLY |
| engine.queue_model | model | OWNER_ONLY |
| engine.quote_distance_bps | bps | AGENT_TUNABLE |
| engine.record_orders | path_prefix | AGENT_TUNABLE |
| engine.reduce_only_exit | switch | AGENT_TUNABLE |
| engine.reduce_only_offset_ticks | ticks | AGENT_TUNABLE |
| engine.reduce_only_taker_after_s | seconds | AGENT_TUNABLE |
| engine.refresh_price_bps | bps | OWNER_ONLY |
| engine.refresh_price_ticks | ticks | AGENT_TUNABLE |
| engine.runtime_json | path | OWNER_ONLY |
| engine.schedule | regime_table | OWNER_ONLY |
| engine.settle_residual | switch | AGENT_TUNABLE |
| engine.settle_slippage_ticks | ticks | AGENT_TUNABLE |
| engine.signal_mode | switch | OWNER_ONLY |
| engine.skew_limit | contracts | AGENT_TUNABLE |
| engine.starting_cash | venue_or_usd | OWNER_ONLY |
| engine.starting_position | mode | OWNER_ONLY |
| engine.strategy | line | OWNER_ONLY |
| engine.symbol | instrument_id | OWNER_ONLY |
| engine.target_notional_usd | usd | OWNER_ONLY |
| engine.usd_cap_exposure_mult | ratio | OWNER_ONLY |
| engine.usd_cap_k | ratio | OWNER_ONLY |
| engine.usd_cap_stop_mult | ratio | OWNER_ONLY |
| engine.wind_down_adverse_bps | bps | OWNER_ONLY |
| engine.wind_down_end | hhmm_utc | OWNER_ONLY |
| engine.wind_down_skew_minutes | minutes | OWNER_ONLY |
| engine.wind_down_skew_ticks | ticks | OWNER_ONLY |
| engine.ws_seconds | seconds | AGENT_TUNABLE |
| link.cancel_latency_us | microseconds | AGENT_TUNABLE |
| link.market_endpoint | host_port | SYSTEM |
| link.order_latency_us | microseconds | AGENT_TUNABLE |
| link.snapshot_out | path | SYSTEM |
| link.venue_endpoint | host_port | SYSTEM |
| link.venue_max_notional | usd | AGENT_TUNABLE |
| link.venue_max_orders | count | OWNER_ONLY |
| link.venue_orders_per_second | orders_per_second | AGENT_TUNABLE |
| link.cancel_latency_us | microseconds | AGENT_TUNABLE |
| link.market_endpoint | host_port | SYSTEM |
| link.order_latency_us | microseconds | AGENT_TUNABLE |
| link.snapshot_out | path | SYSTEM |
| link.venue_endpoint | host_port | SYSTEM |
| link.venue_max_notional | usd | AGENT_TUNABLE |
| link.venue_max_orders | count | OWNER_ONLY |
| link.venue_orders_per_second | orders_per_second | AGENT_TUNABLE |
| link.cancel_latency_us | microseconds | AGENT_TUNABLE |
| link.market_endpoint | host_port | SYSTEM |
| link.order_latency_us | microseconds | AGENT_TUNABLE |
| link.snapshot_out | path | SYSTEM |
| link.venue_endpoint | host_port | SYSTEM |
| link.venue_max_notional | usd | AGENT_TUNABLE |
| link.venue_max_orders | count | OWNER_ONLY |
| link.venue_orders_per_second | orders_per_second | AGENT_TUNABLE |
