#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "app/trend_params.h"
#include "common/types.h"

enum class AppMode
{
    LegacyCsv,
    LegacyUdp,
    Replay,
    L2Replay,
    // A live session: the same L2 delivery path as L2Replay, with the two readers taken from a
    // websocket instead of from files. It carries the same flags, the book, the matching engine, the
    // recorder and the paper broker, because the engine cannot tell a live feed from a replayed one.
    WebSocket,
    // A two leg carry measured over two funding histories rather than replayed against a book: the
    // position is stated, and what is measured is what holding it pays and costs.
    Carry
};

// Phase 5a: one regime of a seat's live schedule (`--schedule=`), the live_config reader's serialization of the
// seat's `schedule:` block. The minutes are the UTC day's, [0, 1440); the size fields are the engine's units, the
// same the --order-size/--inventory-limit flags take; the mode is one of active / reduce_only / wind_down / standby.
struct ScheduleRow
{
    int start_minute = 0;
    int stop_minute = 0;
    std::string mode;
    uint64_t order_size = 0;
    uint64_t inventory_limit = 0;
    double spread_ticks = 0.0;
    double skew_bps = 0.0;
};

struct AppConfig
{
    AppMode mode = AppMode::LegacyCsv;
    std::string path_or_port = "data/scenarios/synthetic_ticks.csv";
    std::string quotes_path;
    // The second book of an `l2_replay` run: its two files. Empty means one book, which is what every recorded
    // run replays. The account, the output files and the delivery path are shared; the book, the strategy and the
    // venue are one per symbol, because the pipeline is one engine and one strategy by construction.
    std::string trades_b_path;
    std::string depth_b_path;
    std::string symbol;
    // The live websocket endpoint of a ws-mode run: host:port from the positional argument, and the
    // HTTP target the handshake asks for, which defaults to "/" and is set by --ws-target=.
    std::string ws_host;
    uint16_t ws_port = 0;
    std::string ws_target = "/";
    // Wall-clock seconds a ws session streams before it stops on its own; 0 runs until the peer
    // closes the connection. It is what a real capture needs, where no one closes the socket for you.
    double ws_seconds = 0.0;
    // Slots in the live feed's one input ring. 0 uses WebSocketFeed::kLiveRingCapacity, which is sized
    // from the measured depth rate and the longest observed trade gap; a venue with a different
    // cadence can size it explicitly.
    std::size_t ws_ring_capacity = 0;
    // Microseconds a live reader sleeps when the stream is empty. 0 spins, which is the lowest-latency
    // answer; a session meant to stay up for hours can give the core back with a small value.
    int64_t idle_wait_us = 0;
    int delay = 0;
    std::string strategy_name = "optimized";
    // The calibration oracle: auto (load the per-symbol config if present), off, require (a missing config is an
    // error). The config path defaults to config/calib/<symbol>.json; the hash is the deploy manifest's expected
    // sha256 of that file (empty = no manifest assertion).
    std::string calib_mode = "auto";
    std::string calib_config;
    std::string calib_expected_hash;
    uint64_t quantity_scale = 1000000;
    // The calibrated model, not the skeptical one. tools/study/calibrate_queue_model.py measures 99.96% of
    // the size that leaves a book level as cancel or amendment rather than trade, so the only free
    // parameter left is where in the queue those cancels sit, and pro-rata is the neutral assumption
    // about that. `conservative` (nothing comes off the queue ahead) and `optimistic` (all of it does)
    // bracket it and remain available as the sensitivity bounds they always were.
    QueueModel queue_model = QueueModel::ProRata;
    bool discard_output = false;
    bool fast_validation = false;
    // 0 keeps the value derived from the instrument spec, which is what every earlier run used:
    // order_size = quantity_scale/1000, inventory_limit = quantity_scale/10. Those derivations read
    // as if quantity_scale encoded an economic scale, but for an instrument whose quantities are
    // already contract counts it does not, and BTC-PERPETUAL ends up with an order size of one
    // contract and an inventory limit of one. These overrides let a run model a size that does not
    // come from the quantity scale, without changing any existing command line.
    uint64_t order_size_override = 0;
    int64_t inventory_limit_override = 0;
    // From --skew-limit: the position the quote skew is normalized against, in engine units. 0 uses the inventory
    // limit; naming it decouples the risk cap from the ratio the strategy quotes against.
    int64_t skew_limit = 0;
    // Pre-trade position limit in quantity units for the pipeline gate. 0 leaves the gate off, which
    // is the historical behaviour; the run still reports the marked exposure against the collateral.
    int64_t position_limit = 0;
    // The two hard limits, both off at 0. `max_exposure_usd` refuses an order whose projected marked
    // exposure would pass it, in USD rather than in shares because the same share count is three times the
    // exposure on a thousand dollar share. `kill_switch_loss_usd` latches once realised plus unrealised
    // reaches that loss, and a latched switch exits what the book holds and then refuses everything else:
    // leaving the position open was the first version, and it is the one behaviour a loss cap must not have,
    // because the control would stop the strategy and keep the risk. The exit is priced -- 5.39 bps on the
    // measured window, fee plus half a tick -- and that price is reported beside the halt.
    double max_exposure_usd = 0.0;
    double kill_switch_loss_usd = 0.0;
    // The cash the account starts with. It is the exposure ceiling as well as the opening balance, and a live
    // run's venue-equity [RECON] compares the venue against it: 1000 is the documented replay account, and a
    // live account that already holds a balance has to pass that balance here or the line reports the break.
    double starting_cash_usd = 1000.0;
    // `--starting-cash=venue` makes the opening balance the venue's own equity at start rather than a number in a file.
    // An account that its own tests trade has a balance that moves, so a copied figure is wrong the next morning -- and
    // this number is also the exposure ceiling and the kill switch's baseline, which makes a stale value a risk limit
    // for an account that does not exist. Adopting the venue's answer makes the at-start [RECON] a tautology by
    // construction (the log says so), and the at-end line stays the accounting check.
    bool starting_cash_from_venue = false;
    // The pre-trade band and the submission bucket. Both off at 0: a fat-finger band of 0 does not look at
    // the price, and a rate of 0 does not look at the clock, which is what keeps every existing run's order
    // flow and output unchanged.
    double fat_finger_bps = 0.0;
    double max_orders_per_second = 0.0;
    uint64_t order_burst = 1;
    // The share of the displayed best size an aggressive order may take in one fill. 1.0 is off.
    double participation_limit = 1.0;
    // The time in force applied to every strategy order. The set flag distinguishes the default from an
    // explicit `--time-in-force=gtc`, so a strategy that chooses its own TIF is not silently overridden by
    // a run that did not ask for one.
    TimeInForce time_in_force = TimeInForce::Gtc;
    bool time_in_force_set = false;
    // Add-liquidity-only for every order the run sends. Off, the default, leaves the venue trading a quote that
    // arrives through the touch, which is a maker paying the taker rate.
    bool post_only = false;
    // Close the position at the end of the input: stop with something on the book and the run has marked it at the
    // midpoint rather than closed it. Off, the default, leaves every recorded number exactly where it was.
    bool close_out = false;
    // From --reduce-only-exit: inside the wind-down the closing side becomes a reduce-only taker at the touch, for what
    // is carried and never more. Off by default; every recorded wind-down was measured on the passive walk.
    bool reduce_only_exit = false;
    // How far through the touch the closing IOC may cross, in basis points of the midpoint. 0 is the touch, which is
    // the in-process book; a live run passes a band because the venue's book is not the market leg's last snapshot.
    double close_out_cross_bps = 0.0;
    // From --flatten-reduce-only: mark the kill-switch close and the --close-out flatten order reduce-only in
    // replay, so a global --post-only override does not cancel it (a live flatten order is already reduce-only), and
    // deliver the end-of-feed close-out at the last book so it fills under order latency (2026-12-24: the order used
    // to sit in flight past the tape end). Off by default: every recorded run's settle convention stays exactly where
    // it was.
    bool flatten_reduce_only = false;
    // What a leftover position would cost to hand over, printed as its own [SETTLE] line: the far side of the touch,
    // `settle_slippage_ticks` past it, plus `settle_taker_bps` of taker fee. A replay's `--close-out` cannot price this
    // -- an IOC at the touch finds no counterparty once the input ends -- so the residual would otherwise be a mark
    // with no cost beside it. Off, the default, leaves every recorded line exactly where it was.
    bool settle_residual = false;
    double settle_taker_bps = 5.0;
    double settle_slippage_ticks = 1.0;
    // The non-market-making signal. A run that does not name --trend-params leaves `set` false and the
    // strategy's own defaults in force.
    TrendParams trend{};
    // Where that line's entry is priced, from --trend-entry=side=own,ticks=1,max_age=200,cooldown=60. Every key is
    // optional and the defaults leave the touch entry and the unbounded order in force, so every recorded trend
    // number keeps the behaviour it was taken with.
    TrendEntryParams trend_entry{};
    // Quote placement, as a half-spread in ticks: 1 puts the quote at the venue touch, 2 is the
    // default the recorded runs use. 0 means "use the default". It exists because the fill count is
    // dominated by where the quote sits, and that has to be measurable rather than argued about.
    double base_spread_ticks = 0.0;
    // The same half width as basis points of the reference price, from --quote-distance-bps:
    // `max(min_half_width_ticks, round(bps / tick_bps))` ticks of the effective tick, so one setting is the same
    // economic distance on every instrument and tick regime. 0 uses the tick form.
    double base_spread_bps = 0.0;
    // The effective venue tick for a replay (replay-only, default off): --venue-tick-size=T sets the tick the replay
    // prices its book, matcher, validators and quote grid on, so a venue that has moved its tickSz can be replayed
    // without editing the compiled InstrumentSpec. Absent (`has_venue_tick_size` false) the compiled spec tick is the
    // effective tick and every recorded run is unchanged. A T differing from the compiled tick is refused unless
    // --venue-tick-ack acknowledges it; an acknowledged override logs a [TICK] warning and uses T.
    bool has_venue_tick_size = false;
    double venue_tick_size = 0.0;
    bool venue_tick_ack = false;
    // From --onesided-inventory-frac: the adding side stops at this share of the inventory cap. 0 quotes both sides.
    double onesided_inventory_frac = 0.0;
    // From --layer-gate-pos-frac (replay-only): skip the adding side's extra layers once |position|/inventory_limit
    // reaches this fraction; the primary quote and the closing side stay. 0 leaves both layers (every recorded run).
    double layer_gate_pos_frac = 0.0;
    // From --aging-add-stop-s / --aging-walk-s / --aging-taker-s / --aging-taker-slice-ct (replay-only): the
    // inventory-aging phases keyed to the seconds since the last reduction (or since the position opened). 0 = off.
    double aging_add_stop_s = 0.0;
    double aging_walk_s = 0.0;
    double aging_taker_s = 0.0;
    uint64_t aging_taker_slice_ct = 0;
    // From --aging-add-stop-mode=hard|soft (replay-only, default hard = the existing silence): soft replaces the
    // age>=S adding-side silence with the A1 v3.1 taper m=clamp((1-u)^P, min_lot/base_clip, 1), u=|position|/L0_eff.
    std::string aging_add_stop_mode = "hard";
    // M2a clip taper (--clip-taper-p, replay-only): adding-side clip x (1-|position|/L0)^p; closing side 100%; 0 = off.
    double clip_taper_p = 0.0;
    // NES native Phase 0 clocks/budget (live keys from research/up-live-keys where promoted; diffusion/min-adverse
    // remain replay-only):
    //   aging clocks: --aging-add-stop-tick-scale=linear|sqrt, --aging-add-stop-diffusion-k=K (+ --aging-add-stop-min-s/
    //   --aging-add-stop-max-s), --aging-add-stop-min-adverse-bps=B, --aging-add-stop-clock=wall|activity;
    //   position-time budget: --aging-budget-u-s=B_u (0 = off), --aging-budget-taper-p=P, --aging-budget-taper-min=M
    //   (contracts floor, 0 = none), --aging-budget-clock=wall|tick|activity, --aging-budget-tick-scale=linear|sqrt;
    //   activity clock: --aging-activity-short-s=60, --aging-activity-median-s=900, --aging-activity-lo=0.25,
    //   --aging-activity-hi=4.0 (short traded-notional window vs rolling median of short-window buckets).
    double aging_add_stop_min_adverse_bps = 0.0;
    double aging_add_stop_diffusion_k = 0.0;
    double aging_add_stop_min_s = 60.0;
    double aging_add_stop_max_s = 1800.0;
    std::string aging_add_stop_tick_scale;
    std::string aging_add_stop_clock = "wall";
    double aging_budget_u_s = 0.0;
    double aging_budget_taper_p = 2.0;
    double aging_budget_taper_min = 0.0;
    std::string aging_budget_clock = "wall";
    std::string aging_budget_tick_scale = "linear";
    double aging_activity_short_s = 60.0;
    double aging_activity_median_s = 900.0;
    double aging_activity_lo = 0.25;
    double aging_activity_hi = 4.0;
    // M3 state-conditional active exit (--state-taker-*, replay-only; frozen protocol §5): enter when |position|/L0 >=
    // u_safe and the market state is active; adding side silent + closing side walks in `passive_ticks`; after `t` s
    // latched, reduce-only IOC slices of min(room, round(slice_frac*L0)) at touch -/+ `walk_ticks` ticks, until flat or
    // the state clears. u_safe = 0 leaves the run unchanged. 27.5 is the frozen sigma_ref (bps/sqrt(min)).
    double state_taker_u_safe = 0.0;
    double state_taker_t = 600.0;
    double state_taker_slice_frac = 0.25;
    double state_taker_walk_ticks = 5.0;
    double state_taker_passive_ticks = 1.0;
    double state_taker_rv_mult = 1.5;
    double state_taker_move_ticks = 2.0;
    double state_taker_move_window_s = 5.0;
    // M4 layer allocation (--layer-frac=F, replay-only; frozen protocol §6): Base's per-side total T = 2*q_base split into
    // L1 = clamp(round(F*T), 1, T-1) at the primary price and L2 = T-L1 at the layer-1 price; F=0.50 = Base. 0 = off.
    double layer_frac = 0.0;
    // P1-1a closing-side give (--close-give-ct-on/--close-give-ct-off/--close-give-ticks, replay-only, default off):
    // while |position| >= close_give_ct_on contracts (hysteresis: stays active until |position| < close_give_ct_off,
    // 0 = same as on) the closing side's primary quote is clamped to at most close_give_ticks ticks behind the
    // closing-side touch. 1 ct = units_per_contract engine units (1e7 on the USDT swaps; 1 in unit tests). 0 = off.
    uint64_t close_give_ct_on = 0;
    uint64_t close_give_ct_off = 0;
    double close_give_ticks = 1.0;
    // P1-1b cancel in-flight adds (--cancel-adds-ct-on/--cancel-adds-ct-off, replay-only, default off): while
    // |position| >= cancel_adds_ct_on contracts (hysteresis: stays active until |position| < cancel_adds_ct_off,
    // 0 = same as on) the adding side's working orders (L1+L2 and any in-flight) are cancelled and no new adding
    // quote is placed; the closing side is never cancelled by this rule. 0 = off.
    uint64_t cancel_adds_ct_on = 0;
    uint64_t cancel_adds_ct_off = 0;
    // I1/I2/I3 (Phase 0, default off; okx-iteration-plan-2026-12-19.md): the dimensionless size and half-spread
    // (--target-notional-usd, --delta0-spread), the L5 per-fill EV and reduce-only silent (--l5-guard,
    // --l5-margin-bps, --l5-capture-ticks), and the vol-scaled cap and skew comfort (--dyn-budget,
    // --dyn-budget-vol-ref-bps, --dyn-budget-lo, --dyn-budget-hi). Off by default; no profile carries them.
    double target_notional_usd = 0.0;
    // Chain 1 USD-ized position cap (replay-only, default off; `--usd-cap-k=K`): L_max,USD = K * target_notional_usd,
    // with the contract cap recomputed from the reference mid on every view. The linked session risk envelope is
    // kill_switch_loss_usd = s * L_max,USD and max_exposure_usd = e * L_max,USD, with the 1x K=4 ratios
    // s = 32/17.20 and e = 132.8/17.20; `--usd-cap-stop-mult`/`--usd-cap-exposure-mult` override s/e. Off at 0.
    double usd_cap_k = 0.0;
    double usd_cap_stop_mult = 1.8604651162790697;      // 32/17.20, the 1x K=4 anchor; live key since research/up-live-keys
    double usd_cap_exposure_mult = 7.720930232558141;   // 132.8/17.20; live key since research/up-live-keys
    // Owner P1 (2026-12-20) merged rule on the I1 target-notional path: --own-share-cap=S_MAX (a fraction in
    // (0,1]; 0 = off; thin-book cap clip <= S_MAX * q_med) and --q-med-window-sec=W (the rolling-median window, 60 s
    // default; needs the cap).  The room lock (clip <= L0 - |position| on the adding side) rides with the cap.
    // Default off; not live-tunable; no profile carries them.
    double own_share_cap = 0.0;
    double q_med_window_sec = 60.0;
    bool delta0_spread = false;
    bool l5_guard = false;
    double l5_margin_bps = 0.0;
    double l5_capture_ticks = 3.0;
    bool dyn_budget = false;
    double dyn_budget_vol_ref_bps = 25.94;
    double dyn_budget_lo = 0.25;
    double dyn_budget_hi = 2.0;
    // Line-C condition-change arms (replay-only; owner round 10; defaults = the always-on I3 behaviour):
    // `--dyn-budget-activate=always|inventory` gates the tightening on rv15 > sigma_ref and
    // |position|/inventory_limit >= --dyn-budget-activate-inv-frac; `--dyn-budget-keep-skew-at-L0` keeps the skew
    // denominator at the configured comfort while only L_eff scales.  Not live keys: a replay arm only.
    std::string dyn_budget_activate = "always";
    double dyn_budget_activate_inv_frac = 0.5;
    bool dyn_budget_keep_skew_at_l0 = false;
    // Owner P1 skew curve (replay-only; default linear = the recorded arithmetic): `--skew-curve=linear|convex|stepped`,
    // `--skew-power=P` (convex exponent, >= 1), `--skew-knee-frac=K` (stepped deadband, [0,1)).  Not live keys.
    std::string skew_curve = "linear";
    double skew_power = 2.0;
    double skew_knee_frac = 0.5;
    // Full-stack archetype glue (live key registered 2026-12-21, OWNER_ONLY): --linear-skew-off zeroes only the
    // proportional inventory shift (`skew_ratio * half_width`), leaving the A-S time-decay term and the comfort
    // denominator (L0 unless --skew-limit) untouched. False by default, so a run that does not name it is bit-identical
    // to the recorded arithmetic; the replay-only prohibition was lifted when the owner ordered C1_as10 live.
    bool linear_skew_off = false;
    // From --high-price-short-cap=price:frac: while the reference price is strictly above `price`, the sell side may
    // not take the position below -frac * inventory_limit. Both 0 (the default) leave every recorded run unchanged;
    // replay-only, so the live-key schema does not carry them.
    double high_price_short_cap_price = 0.0;
    double high_price_short_cap_frac = 0.0;
    // From --high-price-short-cap-dwell-ms=N: the high-price short cap turns on only after the reference price has
    // stayed strictly above the threshold for N ms (0 = the instantaneous B1 rule); replay-only.
    uint64_t high_price_short_cap_dwell_ms = 0;
    // The size throttle: the adding side's size once the carried position is marked against us by this many basis
    // points, and the size it is cut to (zero pauses that side). Zero on the threshold leaves the rule off.
    double throttle_adverse_bps = 0.0;
    uint64_t throttle_units = 0;
    // From --layer-step-bps: the step between extra layers in basis points of the reference price. 0 leaves one tick.
    double layer_step_bps = 0.0;
    // From --amend-instead-of-cancel: move a primary quote in place instead of pulling it and placing again.
    bool amend_instead_of_cancel = false;
    // From --amend-deadband-ticks: how far a target must move away from a resting quote before the amend fires. 0
    // leaves the strategy's own 2.0, which is the deadband the first run was taken with; 1 is the arm registered
    // against it, because the symmetric version amended on a single tick and lost the fills it bought.
    double amend_deadband_ticks = 0.0;
    // From --amend-on-toxicity: amend only while the book is toxic (a short-window mid jump or one-sided flow) and keep
    // the cancel path while it is calm -- the two measured arms, chosen by state instead of by a run. Off by default.
    bool amend_on_toxicity = false;
    // From --toxicity-imbalance: how one-sided the recent flow has to be for that state. 0 leaves the strategy's 0.9.
    double toxicity_imbalance = 0.0;
    // From --signal-mode: which reference price the active_l2 quote is built on -- `baseline` (the mid), `depth`
    // (the mid plus the depth-imbalance shift), `micro` (the size-weighted microprice) or `flow` (the production
    // default: the microprice plus the depth and trade shifts). "flow" is what the strategy hardcoded before the
    // flag, so an absent flag leaves every recorded run unchanged.
    std::string signal_mode = "flow";
    // From --depth-levels: how many book levels the depth imbalance sums (default 5). From --depth-shift-bps: the
    // depth shift in basis points of the reference price instead of a fixed tick count; 0 leaves the strategy's
    // 2-tick shift, so every recorded run is unchanged.
    uint64_t depth_levels = 5;
    double depth_shift_bps = 0.0;
    // From --inventory-tier-frac / --inventory-tier-bps: the state-conditional inventory tier (the D2 UP 12:30-15:30
    // arm, `private/docs/research/design_up_1230_inventory.md`). When |position|/cap >= frac (0 = off) the quote center
    // steps `tier_bps` toward the reducing side -- a step, not the linear skew the as50 cell recorded as negative
    // control. Replay-only until the registered layer-2 bar passes; 0 leaves every recorded run unchanged.
    double inventory_tier_frac = 0.0;
    double inventory_tier_bps = 0.0;
    // From --flow-guard / --trade-window / --toxicity-flow-threshold: the trade-flow guards on active_l2. The
    // defaults are the factory's (on, 16, 0.65); a run that names none reproduces every recorded row.
    bool flow_guard = true;
    uint64_t trade_window = 0;
    double toxicity_flow_threshold = 0.0;
    // From --wind-down-skew-minutes / --wind-down-end / --wind-down-skew-ticks: over the last minutes before a named
    // session end the closing side walks in by up to N ticks and the adding side stops opening. Zero minutes, the
    // default, leaves both sides quoting and every recorded number where it was.
    uint64_t wind_down_skew_minutes = 0;
    double wind_down_end_minute = 0.0;
    double wind_down_skew_ticks = 1.0;
    // From --wind-down-adverse-bps: start the skew only when the carried position is marked against us by at least this
    // many bps. 0, the default, is the unconditional skew every arm before 2026-11-26 ran.
    double wind_down_adverse_bps = 0.0;
    // From --max-hold-seconds / --hold-skew-ticks: once a position is carried past this many seconds, the closing side
    // walks in by this many ticks -- the hold-timer that sheds a stale tail before its carry keeps compounding.
    double max_hold_seconds = 0.0;
    double hold_skew_ticks = 1.0;
    // From --warmup-trades / --warmup-max-wait-s (live keys, 2026-12-26): the active_l2 warmup's trade-count gate and
    // its optional view-clock bound. The defaults (16 trades, 0 = no time bound) are the recorded rule: an active_l2
    // maker quotes only after 16 trade events and 2 valid two-sided views. With --warmup-max-wait-s=T>0 the trade
    // side completes after T seconds of view clock since the reset/first valid view, still requiring 2 valid views.
    // P3/DNA_ZERO_ORDER_DIAG.md: a holiday-thin tape took 17-23 minutes to reach 16 trades, silently.
    uint64_t warmup_trades = 16;
    double warmup_max_wait_s = 0.0;
    // From --as-skew-bps / --session-start: Avellaneda-Stoikov's reservation-price skew, folded into one measurable
    // dimension -- bps of price shift at full inventory and a full session remaining -- and the session's start as the
    // clock it counts down from. Zero, the default, adds nothing and leaves every recorded row where it was.
    double as_skew_bps = 0.0;
    // Replay-only tick-scaled A-S ruler (--as-skew-ticks=N): the A-S skew is N * tick_bps at the view's reference mid
    // (so 10 at UP's 5.56 bps tick = 55.6 bps), same outward rounding as --as-skew-bps; 0 = off; exclusive with
    // --as-skew-bps; takes precedence over a schedule-row skew while named.
    double as_skew_ticks = 0.0;
    // Phase 5a: the regime table, one `start-stop,mode,clip,cap,spread,skew` row a session joined by ';'. The
    // live_config reader serializes the seat's `schedule:` block into this one argument; `parse_schedule` validates
    // the tiling (00:00 to 24:00, no gap or overlap). The live session's FSM that consumes it is the next increment;
    // until it lands the flag is a replay-only table and the live leg refuses it.
    std::string schedule;
    // Minutes of the UTC day; -1 when no --session-start was named. 00:00 is a real midnight start, so it cannot be
    // the unset value (treating 0 as unset silently turned the finite-session clock off for a midnight-to-midnight run).
    double session_start_minute = -1.0;
    // From --max-depth-ratio / --depth-ladder-max: no rung larger than this share of the same side's displayed touch
    // size, and this many rungs for a size above it. The rung default is 4, aligned with the engine's own
    // `depth_ladder_max{4}` so an omitted flag means the same count in the schema and the strategy; `set` records an
    // explicit flag for the validation that refuses --depth-ladder-max without --max-depth-ratio.
    double max_depth_ratio = 0.0;
    uint64_t depth_ladder_max = 4;
    bool depth_ladder_max_set = false;
    // From --trend-signal=burst and --trend-burst: the trend line's signal source and its window, range, imbalance and
    // hold. Off, the default, leaves the recorded EWMA cross in force.
    bool trend_signal_burst = false;
    double trend_burst_ticks = 0.0;
    uint64_t trend_burst_window_ms = 0;
    double trend_burst_obi = 0.0;
    uint64_t trend_burst_hold_views = 0;
    // From --pause-ticks-per-second: the active_l2 volatility halt's threshold. The default is 9.0 ticks/s, aligned
    // with the strategy's own `pause_after_ticks_per_second{9.0}` and the schema; `set` distinguishes an explicit flag
    // from that default so a bps-only run is not read as naming both rulers. An explicit 0 is the off sentinel beside
    // the bps ruler and, alone, still leaves the engine's 9.0 ticks (documented at the flag).
    double pause_ticks_per_second = 9.0;
    bool pause_ticks_per_second_set = false;
    // From --pause-bps-per-second: the same halt in price terms, converted at the current mid. When above zero the bps
    // branch is taken ahead of the tick threshold; the parser refuses a run that explicitly names both rulers positive.
    double pause_bps_per_second = 0.0;
    // From --pause-floor-bps (replay-only; not a live key): a bps/s floor under the tick ruler, so the halt fires at
    // max(ticks/s at the mid, floor) bps/s. Needs the tick ruler (not --pause-bps-per-second); 0 leaves it alone.
    double pause_floor_bps = 0.0;
    // The in-session reduction slice's boundary as a fraction of the inventory cap (0 measures nothing, the default):
    // `[EXECUTION]` prints `inv_above_frac`, `seconds_above_inv_frac` and `pnl_bps_above_cap` only when this is above zero.
    double inv_above_frac = 0.0;
    // How far the inventory-aware strategy moves its quote centre at a full inventory, in ticks: the
    // Avellaneda and Stoikov reservation price in the form this engine can use, where the shift is
    // proportional to the position rather than solved from a risk aversion. 0 uses the strategy's own 2.0.
    double inventory_shift_ticks = 0.0;
    // QueueModel::Lumpy settings: how many whole orders a level decrease is read as, and the seed for
    // the draws. Both default to the model's own choice, so a run without them is reproducible.
    uint64_t queue_lump_chunks = 0;
    uint64_t queue_seed = 0;
    // The share of the displayed size a new quote starts behind, in [0, 1]. 1.0 is the FIFO arrival rule
    // the engine uses by default; smaller values place the quote inside the queue instead of at its back.
    double arrival_share = 1.0;
    // One-way latency between the strategy sending an order and the exchange having it, in microseconds.
    // 0 is a synchronous engine and is what every recorded run uses.
    uint64_t order_latency_us = 0;
    // One-way latency between the strategy sending a cancel and the exchange applying it. 0 is a
    // synchronous engine and is what every recorded run uses.
    uint64_t cancel_latency_us = 0;

    // The order whose queue the run should trace, 0 for none. Reports as [QUEUE_TRACE] lines.
    uint64_t trace_order = 0;
    // Deliver the replay against the wall clock instead of as fast as the file reads, at this speed. A rehearsal
    // is the point: a strategy that watches its own quote age or cancels on a timer only behaves like itself when
    // the market arrives at its real speed, and the delivery's lateness against the schedule is the feed-side
    // number a live session has to watch. Off, which is the default, leaves every recorded number untouched,
    // because pacing changes no decision, only when the decision is made.
    bool live_pacing = false;
    double live_pacing_speed = 1.0;
    // Records the delivered stream instead of only measuring it: --record=PREFIX writes
    // PREFIX_trades.csv and PREFIX_depth.csv in the shapes the replay reads, so a run that was
    // paced or fed live becomes a file that can be replayed again. Empty, the default, records
    // nothing and leaves every recorded number untouched.
    std::string record_prefix;
    // Runs the feed on its own thread and hands each event to the strategy thread over a bounded
    // single-producer ring, which is the shape a live path has and the reason the latency report
    // below exists. Off, the default, keeps the direct path and its output exactly as it was.
    bool feed_thread = false;
    // Ring capacity for the threaded path, 0 for the feed's own default. A capacity the strategy
    // cannot keep up with shows up as backpressure on the feed rather than as a lost event.
    std::size_t ring_capacity = 0;
    // The paper broker: a decorator over the matching engine that models what a broker does and a venue
    // does not, and keeps its own statement of what the venue executed so the run's accounting can be
    // reconciled against a second account of the same session. Off, the default, is the plain engine,
    // and every recorded number stays what it was.
    bool paper_broker = false;
    // The broker's faults, each a count of orders or fills rather than a drawn probability, so a faulted
    // run is reproducible from its command line alone. 0 is no fault, and each needs --paper-broker.
    uint64_t broker_reject_every = 0;
    uint64_t broker_partial_every = 0;
    uint64_t broker_drop_every = 0;
    uint64_t broker_outage_after = 0;
    uint64_t broker_outage_holds = 0;
    // The order gateway: the client side of the order path, wrapped outside the broker. It keeps the
    // client's own record of every order between submission and answer, so a retry under the same client
    // id is absorbed, an answer that never arrives is counted as a timeout, and a cancel for an order that
    // has already finished is visible. Off, the default, is the plain venue, and every recorded number
    // stays what it was.
    bool order_gateway = false;
    // No answer within this many microseconds of market time is a timeout. 0 counts none.
    uint64_t gateway_ack_timeout_us = 0;
    // Send a timed-out order again under the same client id, which the venue refuses as a duplicate.
    bool gateway_retry_on_timeout = false;
    // A maker fee rate the command line supplies, for the runs that ask what a different fee schedule would
    // have produced. The venues' rates are in the instrument specifications, so this is a sensitivity input
    // rather than a schedule, and it is unset for every run whose numbers are recorded as a venue's own.
    bool has_maker_fee_rate = false;
    // From --taker-fee-bps: a taker fee in basis points for a sensitivity run (0 = unset, the venue's own rate: UP
    // 2 bps maker / 5 bps taker in the instrument specification). The taker phase's fills are priced at this rate.
    bool has_taker_fee_rate = false;
    double taker_fee_rate = 0.0;
    // A positional quantity scale is an override of the instrument's own, not the default: each venue's lot step
    // is what makes a unit mean the same thing on every symbol, and the symbols the replay path carries step by
    // 0.001 BTC and by one DOGE.
    bool has_quantity_scale = false;
    double maker_fee_rate = 0.0;
    // A whole broker schedule, for the runs that ask what the account's own terms would have produced: the
    // floor under one order's commission, the fee on the proceeds of a sale, the per-share fees on every
    // execution, the venue's credit for adding liquidity, and a commission per unit that replaces the
    // instrument's own so a broker's monthly volume tier can be priced. `--fee-schedule=min=0.35,regulatory=0.0000206,
    // clearing=0.0002,audit=0.000003,rebate=0.0013` sets five of the six, any subset sets the rest to zero, and a
    // run that names none is priced under the venue's own schedule, which is every recorded row.
    struct ScheduleTerms
    {
        double min_commission_per_order{0.0};
        double regulatory_fee_rate{0.0};
        double clearing_fee_per_share{0.0};
        double audit_fee_per_share{0.0};
        double maker_rebate_per_share{0.0};
        // The per-unit commission this run is charged instead of the instrument's own. It is separate from
        // the terms above and carries its own flag because zero is a *meaningful* value for the others (an
        // unscheduled run has no floor) while the commission's zero would silently wipe the venue's rate:
        // naming `commission` replaces the instrument's figure, and naming any other key leaves it alone.
        // The use it exists for is the volume tier a broker prices by monthly shares, where the same
        // strategy pays a different commission at 100,000 shares a month and at 3,000,000.
        bool has_commission_per_share{false};
        double commission_per_share{0.0};
    };
    bool has_fee_schedule = false;
    ScheduleTerms fee_schedule;
    // The adverse-selection gate: quote only where the capture also covers what passive fills at that distance
    // have actually cost, measured from the market's own prints. It exists on the L2 decision layer that carries
    // the expected-value gate, so it is refused for the other strategies rather than silently ignored.
    bool markout_cover = false;
    // Sample the marked equity once per 60-second bucket and print a [PERFORMANCE] line: span, sample
    // count, the annualization factor, Sharpe, Sortino, Calmar, annualized volatility, maximum drawdown
    // and its longest duration. Off, the default, because the sampling marks the book on every event and
    // every recorded run has to keep the summary it already prints.
    bool metrics = false;
    // The quote-cycle horizon the passive markouts and the implementation shortfall's opportunity term are
    // resolved at. 5 is the count this project has always used; a run that wants to ask whether the edge
    // survives 20 or 60 cycles names it. It changes no decision unless a gate reads the estimate, which is
    // exactly the run that asked for it.
    uint64_t markout_horizon = 5;
    // The execution line's parent order, from --parent=SIDE:QUANTITY:SECONDS. `has_parent` is what makes the
    // run an execution run: the strategy schedules the order and the pipeline measures its shortfall.
    bool has_parent = false;
    Side parent_side = Side::Unknown;
    uint64_t parent_quantity = 0;
    uint64_t parent_horizon_us = 0;
    // The schedule's name and its one parameter: the slice count for twap, the participation fraction for pov,
    // and nothing for market. Kept as text here so the configuration does not depend on the strategy header;
    // application.cpp maps it to the strategy's enum.
    std::string algo = "market";
    uint64_t algo_slices = 10;
    double algo_participation = 0.10;
    // How a slice is sent: `cross` takes the far touch with an IOC, `post:N` rests at the near touch and
    // crosses whatever the slice has not filled after N seconds. Default cross, which is what E1 measured.
    std::string algo_entry = "cross";
    uint64_t algo_post_timeout_seconds = 5;
    // Inventory discipline: above this many quantity units the L2 decision layer reduces the position with a
    // taker order at the touch instead of carrying it. 0, the default, leaves the position carried into the
    // final mark, which is what every run before this flag did.
    int64_t flatten_band = 0;
    // A funding rate history for the replayed instrument, empty for no funding. The replay applies one
    // settlement each time the event clock passes one, reported as a [FUNDING] line that appears only when
    // this is set, so a run without it reproduces the recorded output byte for byte.
    std::string funding_rates_path;
    // Where a run writes its session -- the account, the positions, the marks, the working orders and the clock --
    // and where a second run reads one to take the session over. Empty on either side means that half is off,
    // which is what every recorded run has.
    std::string snapshot_out_path;
    std::string snapshot_in_path;
    // Where a run writes its order leg -- every submission, cancel and execution report, in order -- as
    // <prefix>_orders.csv. Empty, the default, turns it off, which is what every recorded run has. A file written
    // this way is what `RecordedVenue` replays as the venue, which is how a session is checked rather than trusted.
    std::string order_log_path;
    // `--log-book-queue`: append five write-only book-side queue columns (queue_ahead_book, queue_share_book,
    // level_depth_book, sweep_book, order_age_book) to the order record's rows, computed from the engine's own L2
    // view and our tracked resting orders. Off by default, so the record's bytes and every replay are unchanged; it
    // needs `--record-orders` (it has no file otherwise) and nothing in the strategy, matcher or accounting reads it.
    bool log_queue_book = false;
    // `--log-shadow-state`: append the twelve write-only V1 shadow columns (queue tracker, L1 FV/sigma/delta, EV
    // keep/new/eps/decision) after the book-side five, computed from the same L2/trade feed plus the order recorder's
    // events. Off by default; needs `--record-orders` and `--log-book-queue`; nothing in the strategy, matcher or
    // accounting reads it; the 19- and 24-column records are byte-identical when it is off.
    bool log_shadow_state = false;
    // `--log-fair-ref` (log-only, default off): append the quote reference to every `[I1]` line as three fields --
    // `fair_ref` (price, the reference the quote target arithmetic reads), `fair_shift_ticks` (venue ticks,
    // (fair_ref - mid)/tick_size) and `fair_imb` (dimensionless signed depth imbalance of the configured levels, or
    // the wall gate's credible one). Off, every recorded line is byte-identical; nothing in the strategy, matcher or
    // accounting reads the fields.
    bool log_fair_ref = false;
    // `--continuous-replay` (research-only, l2_replay without --live-orders, default off): a schedule's internal
    // standby gap is a pause, not a session end. The first active window starts cold as before; every later
    // active<->standby boundary carries the position, average entry, aging clock, budget and view state instead of
    // resetting them, and only the feed-end close-out (`--close-out`/`--settle-residual`) flattens. Off, every
    // boundary resets and closes out exactly as before, so a recorded run is byte-identical.
    bool continuous_replay = false;
    // Phase 5a (S5): where the live session writes its runtime state JSON (`--runtime-json=`), so the health check can
    // compare the engine's regime and parameters against the schedule at an instant. Empty is a run that writes none.
    std::string runtime_json_path;
    // Where a run replays a recorded order leg: `<prefix>_orders.csv`, written by `--record-orders`, becomes the
    // run's venue, and each report is released once the replay's own clock is past the timestamp it was recorded
    // with. Empty turns it off, which is what every recorded run has.
    std::string order_replay_path;
    // The live order leg: ADR 0005 decision 3's second opt-in. Off, the run's venue is the in-process matcher, which
    // is what every recorded run is; on, it is the relay's order channel over TCP, and `venue_endpoint` names it --
    // there is no default, because a socket guessed is a wrong socket. `venue_max_orders` is the adapter's own
    // submission cap and is required with the flag, because decision 4 puts a bound below the strategy's controls.
    bool live_orders = false;
    std::string venue_endpoint;
    uint64_t venue_max_orders = 0;
    // The adapter's rate bound, in orders per second; 0 is off. The cap above bounds a whole session, which a
    // strategy that replaces its quotes reaches in seconds; this bounds the rate, which is the risk that scales with
    // how wrong the strategy is. A close is exempt from both.
    uint64_t venue_orders_per_second = 0;
    // The adapter's notional cap, in USD, computed by the same helper the accounting uses. 0 is off, which is the
    // default: the count cap above is the one required with the flag, because it is the one that needs no
    // instrument to check. A run that wants a priced cap names one.
    double venue_max_notional_usd = 0.0;
    // The carry mode's second leg, and the second book of an `l2_replay` run that was given one: two modes, one
    // field, because both are asking the same question -- which instrument is the other side of this run. In
    // carry mode `path_or_port` holds the first leg's funding file, because the first path of any mode is the one
    // the positional arguments start with.
    std::string funding_b_path;
    std::string symbol_b;
    // USD held on each carry leg: one leg long and one short, so the account's own exposure is the
    // difference between them and this is the size of each.
    double carry_notional_usd = 10000.0;
    // Which leg is the long one. The mode holds the position the command states rather than choosing a side
    // from the data it is about to measure, so this is an input and not a decision.
    bool carry_leg_a_long = true;
    // How far the fair price has to move before a resting quote is pulled and replaced, in ticks.
    // 0 means "use the strategy default". This is the other half of the fill-rate question: a quote
    // that is replaced on every twitch never holds a queue position long enough to reach the front.
    uint64_t refresh_price_ticks_override = 0;
    // The same refresh threshold as basis points of the last quoted fair price, from --refresh-price-bps: a physical
    // distance that survives a venue tick change (one old tick ~25 bps at 0.04 becomes ~2.5 bps at 0.00001). 0
    // leaves the tick-count ruler in charge; the parser refuses naming both so a run says which ruler it measured.
    double refresh_price_bps = 0.0;
    // From --refresh-floor-bps (replay-only; not a live key): a bps floor under the tick refresh ruler, so the
    // threshold is max(refresh ticks * tick size, floor bps of the last fair price). Needs the tick ruler; 0 leaves it.
    double refresh_floor_bps = 0.0;
    // The decision layer's expected-value gate: a quote must cover the maker fee plus this many extra
    // ticks, and 0 leaves the gate off, which is what every run recorded in the documents asks for.
    double edge_cover_ticks = 0.0;
    // The conditional rule: quote only when the top of book is at least this many ticks wide, and 0 leaves it
    // off, which is what every run recorded in the documents asks for.
    double min_spread_ticks = 0.0;
    // Quote only while the touch is narrower than this many ticks; 0 leaves the ceiling off. The symmetric twin of
    // `min_spread_ticks`: a book that has just widened is a book whose one-tick depth was swept, and quoting into
    // it is taking the falling knife (the spread slice's 4+ tick bucket resolves negative).
    double max_spread_ticks = 0.0;
    // The forced-flow cooldown on `active_l2`: a mid-price range of `jump_ticks` inside `jump_window_ms` pulls the
    // quotes and holds them off for `jump_cooldown_ms`. Any of the three at zero leaves it off, which is what every
    // run recorded in the documents asks for.
    uint64_t jump_window_ms = 0;
    // The wall-persistence gate (the owner's sequence A7 #3): a book level counts as credible depth only after it has
    // stood for `wall_gate_ms`, and `wall_gate_binary` zeroes a young level instead of weighting it by its age. 0
    // leaves the gate off, which is every recorded run. Offline: the high-`wall_fade` fills' 5 s markout separation
    // is -8.8..-11.0 bps, day-clustered t -4.0..-5.2 (2026-12-07).
    uint64_t wall_gate_ms = 0;
    bool wall_gate_binary = false;
    // Normalise the gated imbalance by the raw depth sum instead of the credible one: the gate can only damp the
    // imbalance (the churn fix), never flip it across the mid.
    bool wall_gate_norm_raw = false;
    // The single-sided flow bias (the Hawkes line's layer-2 first arm): when the recent trade imbalance reaches
    // `single_sided_enter` one-sided, the side the flow would hit is not quoted, and it stays paused until the flow
    // relaxes below `single_sided_exit` (the hysteresis band). The strategy code existed; the flags expose it to a
    // replay arm. Both 0 leave every recorded run unchanged.
    double single_sided_enter = 0.0;
    double single_sided_exit = 0.0;
    // The Hawkes same-side flow nowcast's arm (the owner's A7 #8): the decay of the taker intensity (ms) and the share
    // above which the side the flow hits is pulled. Both 0 leave every recorded run unchanged.
    double hawkes_tau_ms = 0.0;
    double hawkes_ratio = 0.0;
    // The conditional arm's move threshold (bps): a pull only when the 1 s mid return already exceeds it; 0 keeps the
    // unconditional arm.
    double hawkes_move_bps = 0.0;
    // The hold arm: cancel the pulled side on the crossing print and re-quote after this many ms (0 keeps the
    // recorded per-view zeroing).
    uint64_t hawkes_hold_ms = 0;
    // The displayed-imbalance hysteresis (the owner's 2026-12-07 UP direction 4): the touch imbalance magnitude at or
    // above which the thin side's new quote goes `obi_adverse_ticks` ticks further from the mid instead of stepping
    // into it. A zero threshold leaves every recorded run unchanged.
    double obi_adverse_threshold = 0.0;
    double obi_adverse_ticks = 1.0;
    // The B5 top-1 imbalance guard (replay-only): at or above this touch-imbalance magnitude the at-risk side is
    // cancelled and withheld (imb >= X the ask, imb <= -X the bid), with no hysteresis or cooldown. 0 leaves it off,
    // so every recorded run stands; absent from the live-key schema.
    double obi_cancel_threshold = 0.0;
    // V2 Module 2 generic depth-adaptive sizing (replay-only, default off; out/v2daswork): coin-agnostic depth +
    // natural-turnover sizing, see strategy/maker/v2_das.h. One global parameter set; USD floors/caps are global risk
    // limits; absent from the live schema. Armed when target_frac and lmax_frac are both > 0.
    uint64_t v2_das_levels = 5;
    double v2_das_target_frac = 0.0;
    double v2_das_target_floor_usd = 0.75;
    double v2_das_target_cap_usd = 4.30;
    double v2_das_lmax_frac = 0.0;
    double v2_das_lmax_floor_usd = 6.0;
    double v2_das_lmax_cap_usd = 60.0;
    uint64_t v2_das_turnover_window_s = 300;
    double v2_das_turnover_ref = 1.0;
    double v2_das_turnover_exp = 0.5;
    double v2_das_turnover_floor = 0.5;
    double v2_das_turnover_cap = 1.0;
    // H2 risk/exposure normalizer (replay-only, default off; V2_DAS_H2_PREREG.md): no fixed-dollar target/L_max
    // tiers; robust 60 s median depth, rate-limited L_max, and clip/L_max bound to the --max-exposure-usd room
    // before fills. The H2 arms pass h2=1 + target/lmax fracs and none of the legacy usd tiers.
    bool v2_das_h2 = false;
    // H2b (2026-12-27): base-like envelope (L_max = 0.03*depth, target = L_max_eff/--usd-cap-k), resting-add cancel,
    // m_eff=1 when the exposure room binds. Requires --v2-das-h2=1; defaults off.
    bool v2_das_h2b = false;
    double v2_das_h2b_floor_frac = 0.0;    // H2c-1F: L_max floor as a fraction of E_eff (0=off; 0.80)
    double v2_das_h2b_drop_cap_frac = 0.0; // H2c-2C: max 1-min L_max fall (0=off; 0.25)
    uint64_t v2_das_depth_window_s = 60;
    uint64_t v2_das_depth_min_samples = 20;
    double v2_das_lmax_rate_up_per_s = 0.05;
    double v2_das_lmax_rate_down_per_s = 0.01;
    double v2_das_exposure_headroom_frac = 0.20;
    double jump_ticks = 0.0;
    uint64_t jump_cooldown_ms = 0;
    // The same cooldown written in basis points of the current mid: when `jump_bps > 0` the trigger compares the
    // window's range in bps rather than in ticks, so one setting means the same thing across instruments and mid levels.
    // The parser refuses a run that names both rulers.
    double jump_bps = 0.0;
    // From --jump-bps-per-tick: the tick-scaled ruler, `max(20, K * tick_bps)` bps on each view (the 20 bps floor is
    // `ActiveL2MarketMakerConfig::kJumpFloorBps`), so K is a multiple of the instrument's tick and the floor keeps a
    // small-tick instrument off ordinary noise. 0 leaves the fixed rulers; the parser refuses naming it with either.
    double jump_bps_per_tick = 0.0;
    // The directional shield: a downward jump freezes only the bid and an upward one only the ask, so the other side
    // keeps quoting to catch the post-sweep refill. Off by default; it needs the window, a ruler and the cooldown.
    bool jump_directional = false;
    // The directional safe-side re-price: on a directional freeze the side the sweep did NOT hit is re-quoted to the
    // current fair at once instead of being held at its pre-jump price by the queue-hold rule (the measured fill loss
    // of the directional arm). Off by default, so every recorded run stands; it does nothing without --jump-directional.
    bool jump_safe_reprice = false;
    // The reduce-only kill: instead of the halted stop, the opening side goes silent and a closing side keeps
    // quoting (clamped to the position, leaned in by reduce_only_offset_ticks, and crossing after
    // reduce_only_taker_after_s without a reduction). Off by default; the halting latch itself is unchanged.
    bool kill_switch_reduce_only = false;
    // The A-S skew's clock: off is the session fraction (T - t), on is the steady-state constant tau for a 24/7 seat
    // whose day has no natural close. Zero-as-off keeps every recorded run on the session clock.
    bool as_skew_steady = false;
    // The skew's volatility scaling: the A-S bps times clamp((sigma_local / this reference)^2, 0.5, 2.5); 0 disables the
    // scaling and leaves the fixed bps every recorded run carries.
    double as_skew_vol_scale_ref = 0.0;
    // The same reference in physical bps/s, from --as-skew-vol-scale-ref-bps: flow speed (volatility_ticks * tick_bps)
    // over a fixed bps/s reference, so a tick change does not move the ratio (at 0.00001 the same tape reads ~10x the
    // tick speed and a ticks/s reference squares that into the 2.5 clamp). 0 leaves the ticks/s reference in charge;
    // the parser refuses naming both.
    double as_skew_vol_scale_ref_bps = 0.0;
    // The large-tick inward rounding: with the skew on, the closing side moves a whole tick towards the trade when
    // its shifted target is at least 0.3 tick into the move. Off by default -- it is measured as its own arm, not a
    // side effect of naming a skew.
    bool as_skew_inward_round = false;
    // The depth-depletion pre-warning (the v2 #4): the top-five depth drop percent over the 500 ms window, the bid
    // retreat distance in ticks and the retreat's time-to-live. All zero leave every recorded run unchanged.
    double depth_depletion_pct = 0.0;
    double depth_depletion_ticks = 0.0;
    double depth_depletion_ttl_ms = 0.0;
    // The ML toxicity gate (the M2 line, replay-only): the cal-frozen GBDT-B's p over the frozen cal quantile retreats
    // a side with `ml_toxicity_ticks` for `ml_toxicity_ttl_ms`. `ml_toxicity_quantile` is 1/2/5 (the cal top
    // 1%/2%/5% threshold), 0 is off; the defaults are the #4's own 2 ticks / 300 ms action.
    int ml_toxicity_quantile = 0;
    double ml_toxicity_ticks = 2.0;
    double ml_toxicity_ttl_ms = 300.0;
    // The S0 cadence-isolation arm: evaluate the ML gate at every view instead of the training grid's 100 ms throttle.
    // Replay-only, inert without `ml_toxicity_quantile`; the model and the thresholds are unchanged.
    bool ml_toxicity_per_view = false;
    // The S1 inventory asymmetry: with |position|/inventory_limit above this fraction, the ML gate retreats only the
    // exposure-increasing side; the reducing side is exempt unless its score clears the top 0.5% threshold. 0 is off.
    double ml_toxicity_inventory_frac = 0.0;
    // Which frozen model the gate scores with: 1 = the M2 GBDT-B, 2 = the S2 weighted refit. Replay-only.
    int ml_toxicity_model = 1;
    // The S3 conditional vote: with the band on the model fires only inside this depth-drop band (the #4's own 30%
    // threshold is the hard trigger above it), or below it only on the top-0.5% score with the taker flow extreme in
    // the adverse direction. `ml_toxicity_band_lo_pct` 0 disables the S3 logic.
    double ml_toxicity_band_lo_pct = 0.0;
    double ml_toxicity_band_hi_pct = 0.0;
    double ml_toxicity_extreme_taker = 0.0;
    // The R1 feature export (replay-only): the CSV prefix the per-view feature rows are written to; empty is off.
    std::string ml_feature_dump;
    int ml_feature_dump_every = 1;
    // The v2 external flat model (replay-only): the bundle `--ml-toxicity-flat-model` names. Empty is off, and the
    // gate scores with the compile-time model above; a live run refuses the flag, because the v2 model has no live
    // cell until the owner promotes one. The bundle carries every fold's trees and the fold's per-instrument tau.
    std::string ml_flat_model_path;
    // The inventory-scaled clip (the large-tick volume skew, the 2026-12-10 arm): `<|position|/cap percent>:<scale>`
    // bands; empty is off. The adding side's NEW quotes scale by the band the carried inventory has crossed, while
    // the prices and the closing side keep their size. Replay/CLI only until an arm passes (the schema key is added
    // with the live cell, the Hawkes precedent).
    std::vector<std::pair<double, double>> volume_skew;
    double reduce_only_offset_ticks = 0.0;
    double reduce_only_taker_after_s = 0.0;
    // The asymmetric refresh: a quote that would move towards the market waits until the fair price has been still
    // for this long, while a quote that retreats goes out at once. 0 leaves the symmetric behaviour every recorded
    // run was measured with.
    uint64_t advance_debounce_ms = 0;
    // The closing side's distance while the position is not flat, in ticks. 0 leaves the symmetric distance.
    double close_side_ticks = 0.0;
    // The exit-side floor, from --close-floor-ticks / --close-floor-frac: while the position is carried (and, with a
    // positive frac, once |position|/inventory_limit reaches it) the reducing side may not be quoted closer than this
    // many ticks to the fair price. Both 0 leave every recorded run's geometry unchanged, and the flags are replay-only
    // until an arm passes, so a live file cannot carry them.
    double close_floor_ticks = 0.0;
    double close_floor_frac = 0.0;
    // The deep-band exit-size instrument (--exit-size-frac/--exit-state-ticks/--exit-state-frac): while |q|/limit is at
    // or beyond the band and the episode's adverse displacement is still under the drift boundary -- and neither #4
    // retreat is on -- the reducing side quotes `frac` of its size. 0 leaves every recorded run's sizes unchanged.
    double exit_size_frac = 0.0;
    double exit_state_ticks = 16.0;
    double exit_state_frac = 0.8;
    // The deep-band entry widening (--entry-widen-ticks/--entry-widen-frac): while |q|/limit is at or beyond the band the
    // adding side's target moves this many ticks further from the fair. 0 leaves every recorded run's geometry unchanged.
    double entry_widen_ticks = 0.0;
    double entry_widen_frac = 0.8;
    // The state-routed exit (the owner's four-phase plan, Phase 2): the engine's own jump gate routes the quiet state
    // (the hold timer runs) from the drift state (no hold, the adding side suppressed, one deep-band reduce-only bleed).
    // Both default false; replay-only, the live-key schema does not carry them.
    bool state_routed_exit = false;
    bool state_routed_no_taker = false;
    // Extra passive layers behind the primary quote, one tick further out each. 0 leaves one layer a side.
    uint64_t extra_layers = 0;
    // 0 disables per-stage profiling. Otherwise this is the sampling interval in events,
    // so 64 times the 64th event of every 64.
    uint64_t profile_sample_interval = 0;
    // Non-fatal configuration notes printed once at startup (never a refusal, never a strategy change). The first is
    // D1: --reduce-only-exit set without the wind-down clock is inert, which is NES's current live configuration and
    // its existing behaviour is kept; the warning makes the inertness visible without moving the seat.
    std::vector<std::string> warnings;
};

std::string to_abs_path(const std::string& input_path);
bool parse_config(int argc, char** argv, AppConfig& cfg, std::string& error);

// The regime table's parser: the serialized rows, a tiling of the UTC day; a gap, an overlap, a start before 00:00,
// an end before 24:00, an unknown mode and a malformed row are each refused with a sentence naming the row.
bool parse_schedule(std::string_view text, std::vector<ScheduleRow>& rows, std::string& error);
void print_usage(const char* executable);
