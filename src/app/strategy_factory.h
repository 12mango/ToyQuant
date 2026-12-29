#pragma once

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "app/trend_params.h"
#include "common/instrument_spec.h"
#include "lines/legacy/l1_market_maker_config.h"
#include "strategy/execution/execution_l2.h"
#include "strategy/strategy.h"

namespace toyquant::ml_toxicity
{
class FlatModel;
}

// Everything only the frozen L1 line reads. Five flat fields became one member so that the live
// configuration does not sit beside knobs it never touches, and so that the one place an L1 type is
// visible in this header is a single name a reader can skip. `FlowAwareMarketMakerConfig` still comes
// from `lines/legacy/`, because the type belongs to that line: moving it here would be a change to the
// frozen code rather than to this seam.
struct L1StrategyConfig
{
    FlowAwareMarketMakerConfig flow_config{};
    double risk_threshold = 0.60;
    double stress_spread_multiplier = 2.5;
    double minimum_stress_quantity_ratio = 0.10;
    double fee_spread_multiplier = 0.40;
};

// Everything make_strategy can be told. These used to be eleven positional arguments, seven of them
// doubles, so a call site could transpose two of them and still compile: the four L1 knobs are all
// fractions and the two overrides are both counts. Named members make that mistake impossible to write.
struct StrategyFactoryConfig
{
    const InstrumentSpec* instrument = nullptr;

    // The frozen L1 line's own settings. A run that selects an L1 name reads them; nothing else does.
    L1StrategyConfig l1{};

    // Overrides handed to the L2 configs, where 0 means "keep the strategy's own default".
    uint64_t order_size_override = 0;
    int64_t inventory_limit_override = 0;
    // From --skew-limit: the position the quote skew is normalized against, in engine units. 0 uses the inventory
    // limit, so a run that does not name it keeps every recorded number.
    int64_t skew_limit = 0;
    // From --reduce-only-exit: the wind-down flattens through a reduce-only taker at the touch instead of the passive walk.
    bool reduce_only_exit = false;
    double base_spread_ticks_override = 0.0;
    // The same distance in basis points of the reference price, from --quote-distance-bps; the strategy turns it into
    // `max(min_ticks, round(bps / tick_bps))` ticks of the effective tick. 0 leaves the tick-count form.
    double base_spread_bps = 0.0;
    // Whether an explicit effective venue tick (--venue-tick-size, replay-only) is in force: it lowers the bps rule's
    // floor from the recorded two ticks to one and gives the grid snaps the 1e-9-tick tolerance a fine tick needs.
    // False is every recorded run.
    bool explicit_venue_tick = false;
    // The Phase-0 I1/I2/I3 policy (default off; okx-iteration-plan-2026-12-19.md): the target-notional size, the
    // delta0 half-spread, the L5 per-fill EV guard and its margin/capture, and the vol-scaled cap/comfort budget.
    double target_notional_usd = 0.0;
    // Chain 1 USD-ized cap (replay-only, default off): --usd-cap-k=K>0, L_max,USD = K * target_notional_usd.
    double usd_cap_k = 0.0;
    // Owner P1 merged rule: the thin-book own-share cap and its rolling-median window (default off).
    double own_share_cap = 0.0;
    double q_med_window_sec = 60.0;
    // Owner P1 skew curve (replay-only; default linear).
    std::string skew_curve = "linear";
    double skew_power = 2.0;
    double skew_knee_frac = 0.5;
    // Full-stack glue (live key engine.linear_skew_off): zero only the proportional inventory shift; A-S stays active.
    bool linear_skew_off = false;
    bool delta0_spread = false;
    bool l5_guard = false;
    double l5_margin_bps = 0.0;
    double l5_capture_ticks = 3.0;
    bool dyn_budget = false;
    double dyn_budget_vol_ref_bps = 25.94;
    double dyn_budget_lo = 0.25;
    double dyn_budget_hi = 2.0;
    // Line-C condition-change arms (replay-only; defaults = the always-on I3 behaviour): the inventory activation gate
    // and the keep-skew-at-comfort arm.
    bool dyn_budget_activate_inventory = false;
    double dyn_budget_activate_inv_frac = 0.5;
    bool dyn_budget_keep_skew_at_l0 = false;
    // The adding side stops at this fraction of the inventory cap, from --onesided-inventory-frac. 0 quotes both sides.
    double onesided_inventory_frac = 0.0;
    // The layer-2 inventory gate (--layer-gate-pos-frac) and the inventory-aging phases (--aging-*-s,
    // --aging-taker-slice-ct): replay-only inventory rules; all zero leaves every recorded run unchanged.
    double layer_gate_pos_frac = 0.0;
    double aging_add_stop_s = 0.0;
    double aging_walk_s = 0.0;
    double aging_taker_s = 0.0;
    uint64_t aging_taker_slice_ct = 0;
    // A1 v3.1 soft-age substitute (--aging-add-stop-mode=hard|soft, replay-only, default hard = existing silence).
    std::string aging_add_stop_mode = "hard";
    // M2a clip taper, M3 state-conditional active exit and M4 layer allocation (offline re-design; replay-only, default off).
    double clip_taper_p = 0.0;
    // NES native Phase 0 (replay-only, default off/neutral; not in the 91 live keys):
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
    double state_taker_u_safe = 0.0;
    double state_taker_t = 600.0;
    double state_taker_slice_frac = 0.25;
    double state_taker_walk_ticks = 5.0;
    double state_taker_passive_ticks = 1.0;
    double state_taker_rv_mult = 1.5;
    double state_taker_move_ticks = 2.0;
    double state_taker_move_window_s = 5.0;
    double layer_frac = 0.0;
    // P1-1a closing-side give and P1-1b cancel in-flight adds (replay-only, default off): the two |position| hysteresis
    // pairs in contracts and the closing-side distance in ticks; all off at zero and 1.0.
    uint64_t close_give_ct_on = 0;
    uint64_t close_give_ct_off = 0;
    double close_give_ticks = 1.0;
    uint64_t cancel_adds_ct_on = 0;
    uint64_t cancel_adds_ct_off = 0;
    // The high-price short-inventory cap, from --high-price-short-cap=price:frac: while the reference price is above
    // the threshold the sell side may not take the position below -frac * inventory_limit. 0/0 leave the run unchanged.
    double high_price_short_cap_price = 0.0;
    double high_price_short_cap_frac = 0.0;
    // The B2 dwell gate of the high-price short cap, from --high-price-short-cap-dwell-ms; 0 is instantaneous.
    uint64_t high_price_short_cap_dwell_ms = 0;
    // From --throttle-adverse-bps/--throttle-units: cut the adding side to that size once the position is that far under
    // water. Zero on the threshold leaves it off.
    double throttle_adverse_bps = 0.0;
    uint64_t throttle_units = 0;
    // The step between extra layers in basis points, from --layer-step-bps; 0 leaves one tick a layer.
    double layer_step_bps = 0.0;
    // From --amend-instead-of-cancel: the strategy moves a primary quote in place rather than pulling and placing it.
    bool amend_instead_of_cancel = false;
    // From --amend-deadband-ticks: how far the target must retreat before that amend fires; 0 leaves the strategy's 2.0.
    double amend_deadband_ticks = 0.0;
    // From --amend-on-toxicity: amend only while the book is toxic (a short-window range or one-sided flow).
    bool amend_on_toxicity = false;
    // From --toxicity-imbalance: how one-sided the recent flow must be for that state; 0 leaves the strategy's 0.9.
    double toxicity_imbalance = 0.0;
    // From --signal-mode: the active_l2 reference price (baseline/depth/micro/flow); "flow" is the production default
    // and an absent flag leaves every recorded run unchanged.
    std::string signal_mode = "flow";
    // From --depth-shift-bps: the depth signal's shift as basis points of the reference price; 0 leaves the
    // strategy's fixed 2-tick shift, so every recorded run is unchanged.
    double depth_shift_bps = 0.0;
    // From --log-fair-ref (log-only, default off): append fair_ref / fair_shift_ticks / fair_imb to each [I1] line.
    bool log_fair_ref = false;
    // From --inventory-tier-frac / --inventory-tier-bps: the state-conditional inventory tier (the D2 UP arm); both 0
    // leave every recorded run unchanged.
    double inventory_tier_frac = 0.0;
    double inventory_tier_bps = 0.0;
    // From --flow-guard / --trade-window / --toxicity-flow-threshold: the flow guards; the defaults keep the factory set.
    bool flow_guard = true;
    uint64_t trade_window = 0;
    double toxicity_flow_threshold = 0.0;
    // From --wind-down-skew-minutes / --wind-down-end / --wind-down-skew-ticks: the maker's own inventory skew over the
    // last minutes before a named session end. Zero minutes leaves both sides quoting.
    uint64_t wind_down_skew_minutes = 0;
    double wind_down_end_minute = 0.0;
    double wind_down_skew_ticks = 1.0;
    // From --wind-down-adverse-bps: the adverse mark the tail has to carry before the skew starts; 0 is unconditional.
    double wind_down_adverse_bps = 0.0;
    // From --max-hold-seconds / --hold-skew-ticks: the hold-timer's age ceiling and the closing-side walk.
    double max_hold_seconds = 0.0;
    double hold_skew_ticks = 1.0;
    // From --warmup-trades / --warmup-max-wait-s: the active_l2 warmup's trade count and view-clock bound (default
    // 16 / 0 = the recorded 16-trade, 2-valid-view rule; the bound still requires the 2 valid views).
    uint64_t warmup_trades = 16;
    double warmup_max_wait_s = 0.0;
    // From --as-skew-bps / --session-start: the time-decaying skew and the clock it counts down from. The session
    // start is minutes of the UTC day; -1 is the unset sentinel so that a genuine 00:00 start is not read as absent.
    double as_skew_bps = 0.0;
    double as_skew_ticks = 0.0;
    double session_start_minute = -1.0;
    // From --max-depth-ratio / --depth-ladder-max: the per-rung cap on the displayed touch size and the rung count.
    // The rung default is 4, the engine's own count, so an omitted flag and a schema-defaulted one agree.
    double max_depth_ratio = 0.0;
    uint64_t depth_ladder_max = 4;
    // From --trend-signal=burst and --trend-burst: the trend line's signal source and its shape.
    bool trend_signal_burst = false;
    double trend_burst_ticks = 0.0;
    uint64_t trend_burst_window_ms = 0;
    double trend_burst_obi = 0.0;
    uint64_t trend_burst_hold_views = 0;
    // From --pause-ticks-per-second: the active halt's threshold, defaulting to the strategy's own 9.0 (the schema and
    // engine default). An explicit 0 beside the bps form is the off sentinel; the bps branch takes precedence when set.
    double pause_ticks_per_second = 9.0;
    // From --pause-bps-per-second: the same halt in price terms, converted at the current mid. When above zero it is the
    // ruler the strategy reads; the parser refuses a run that explicitly names both rulers positive.
    double pause_bps_per_second = 0.0;
    // From --pause-floor-bps (replay-only): the bps/s floor under the tick halt ruler; 0 leaves the tick ruler alone.
    double pause_floor_bps = 0.0;
    // The inventory-aware strategy's quote shift at a full inventory, in ticks. 0 leaves its own default.
    double inventory_shift_ticks_override = 0.0;
    uint64_t refresh_price_ticks_override = 0;
    // From --refresh-price-bps: the same refresh threshold in basis points of the last quoted fair price. 0 leaves
    // the tick-count ruler in charge; the parser refuses naming both.
    double refresh_price_bps = 0.0;
    // From --refresh-floor-bps (replay-only): the bps floor under the tick refresh ruler; 0 leaves the tick ruler alone.
    double refresh_floor_bps = 0.0;
    // The decision layer's expected-value gate: extra ticks a quote has to cover on top of the maker fee.
    // 0 leaves the gate off, which is what every run recorded in the documents asks for.
    double edge_cover_ticks_override = 0.0;
    // The adverse-selection gate: the cover a quote needs includes what passive fills at its distance have
    // actually cost in this window, as measured from the venue's own prints. Off by default.
    bool markout_cover = false;
    // Inventory discipline: above this many quantity units the L2 decision layer reduces the position with a
    // taker order at the touch instead of carrying it. 0 leaves every position held to the end.
    int64_t flatten_band_units = 0;
    // The conditional rule: quote only when the top of book is at least this many ticks wide. 0 leaves it off.
    double min_spread_ticks_override = 0.0;
    double max_spread_ticks_override = 0.0;
    // The wall-persistence gate's two keys, passed to the signal block of the depth strategies (0 = off).
    uint64_t wall_gate_ms = 0;
    bool wall_gate_binary = false;
    bool wall_gate_norm_raw = false;
    // The single-sided flow bias's hysteresis band (0 = off), passed to the active_l2 signal block.
    double single_sided_enter = 0.0;
    double single_sided_exit = 0.0;
    // The Hawkes flow-nowcast arm's decay and share (0 = off).
    double hawkes_tau_ms = 0.0;
    double hawkes_ratio = 0.0;
    double hawkes_move_bps = 0.0;
    uint64_t hawkes_hold_ms = 0;
    // The displayed-imbalance hysteresis: the touch imbalance magnitude and the thin side's widening in ticks
    // (0 = off).
    double obi_adverse_threshold = 0.0;
    double obi_adverse_ticks = 1.0;
    // The B5 top-1 imbalance guard: the magnitude at or above which the at-risk side is cancelled and withheld
    // (0 = off). Replay-only, active_l2's quote path.
    double obi_cancel_threshold = 0.0;
    // V2 Module 2 generic DAS (replay-only, default off; out/v2daswork): coin-agnostic depth + natural-turnover
    // sizing; one global parameter set; see strategy/maker/v2_das.h.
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
    // H2 risk/exposure normalizer (replay-only, default off): dimensionless target/L_max, robust depth, rate-limited
    // L_max, and the seat exposure ceiling passed to the module so the room is the actual --max-exposure-usd.
    bool v2_das_h2 = false;
    bool v2_das_h2b = false;
    double v2_das_target_k = 0.0; // K = --usd-cap-k for H2b target = L_max_eff / K
    double v2_das_h2b_floor_frac = 0.0;
    double v2_das_h2b_drop_cap_frac = 0.0;
    uint64_t v2_das_depth_window_s = 60;
    uint64_t v2_das_depth_min_samples = 20;
    double v2_das_lmax_rate_up_per_s = 0.05;
    double v2_das_lmax_rate_down_per_s = 0.01;
    double v2_das_exposure_headroom_frac = 0.20;
    double max_exposure_usd = 0.0;
    // The forced-flow cooldown: a mid-price range of `jump_ticks` inside `jump_window_ms` pulls the quotes and holds
    // them off for `jump_cooldown_ms`. Any of the three at zero leaves it off.
    uint64_t jump_window_ms = 0;
    double jump_ticks = 0.0;
    uint64_t jump_cooldown_ms = 0;
    double jump_bps = 0.0;
    // From --jump-bps-per-tick: the tick-scaled jump ruler `max(20, K * tick_bps)`; the parser refuses naming it with
    // the fixed bps or tick rulers.
    double jump_bps_per_tick = 0.0;
    bool jump_directional = false;
    bool jump_safe_reprice = false;
    double reduce_only_offset_ticks = 0.0;
    double reduce_only_taker_after_s = 0.0;
    bool as_skew_steady = false;
    double as_skew_vol_scale_ref = 0.0;
    // From --as-skew-vol-scale-ref-bps: the same A-S volatility reference in physical bps/s. 0 leaves the ticks/s
    // reference in charge; the parser refuses naming both.
    double as_skew_vol_scale_ref_bps = 0.0;
    bool as_skew_inward_round = false;
    double depth_depletion_pct = 0.0;
    double depth_depletion_ticks = 0.0;
    double depth_depletion_ttl_ms = 0.0;
    // The ML toxicity gate (the M2 line): the frozen cal quantile cell (1/2/5, 0 off) and the retreat's ticks/ttl.
    int ml_toxicity_quantile = 0;
    double ml_toxicity_ticks = 2.0;
    double ml_toxicity_ttl_ms = 300.0;
    bool ml_toxicity_per_view = false;
    double ml_toxicity_inventory_frac = 0.0;
    int ml_toxicity_model = 1;
    std::function<void(uint64_t, double, double, const double*, const double*, bool, bool)> ml_feature_sink;
    double ml_toxicity_band_lo_pct = 0.0;
    double ml_toxicity_band_hi_pct = 0.0;
    double ml_toxicity_extreme_taker = 0.0;
    // The v2 external flat model, shared with the application that loaded it (null when the run names no bundle).
    std::shared_ptr<const toyquant::ml_toxicity::FlatModel> ml_flat_model;
    // The inventory-scaled clip (the large-tick volume skew): `<percent>:<scale>` bands, empty is off.
    std::vector<std::pair<double, double>> volume_skew;
    // The asymmetric refresh: only the side that would move towards the market waits for the fair to settle. 0 leaves
    // the symmetric behaviour.
    uint64_t advance_debounce_ms = 0;
    // The closing side's distance while the position is not flat, in ticks; 0 leaves the symmetric distance.
    double close_side_ticks_override = 0.0;
    // The exit-side quote floor, from --close-floor-ticks / --close-floor-frac; 0/0 leave the geometry unchanged.
    double close_floor_ticks_override = 0.0;
    double close_floor_frac_override = 0.0;
    // The deep-band instruments: the exit-size reduction and the entry-side widening (0/16/0.8 defaults = off).
    double exit_size_frac_override = 0.0;
    double exit_state_ticks_override = 16.0;
    double exit_state_frac_override = 0.8;
    double entry_widen_ticks_override = 0.0;
    double entry_widen_frac_override = 0.8;
    // The state-routed exit (Phase 2); false leaves every recorded run unchanged.
    bool state_routed_exit = false;
    bool state_routed_no_taker = false;
    // Extra passive layers behind the primary quote; 0 leaves one layer a side.
    uint64_t extra_layers = 0;
    // The non-market-making signal, from --trend-params. `set` false leaves the strategy's own defaults.
    TrendParams trend{};
    // Where that line's entry is priced, from --trend-entry. The defaults are the touch entry every recorded run had.
    TrendEntryParams trend_entry{};
    // The execution line's parent order, from --parent and --algo. A side of Unknown means no parent, which is
    // what every strategy name except execution_l2 expects.
    struct ExecutionParams
    {
        Side side{Side::Unknown};
        uint64_t quantity{0};
        uint64_t horizon_us{0};
        ExecutionAlgo algo{ExecutionAlgo::Market};
        uint64_t slices{10};
        double participation{0.10};
        // Post-first entry: rest at the near touch and cross what the slice has not filled after the timeout.
        bool post_first{false};
        uint64_t post_timeout_us{0};
    } execution{};
};

std::unique_ptr<Strategy> make_strategy(const std::string& strategy_name,
                                        const StrategyFactoryConfig& config = {});
