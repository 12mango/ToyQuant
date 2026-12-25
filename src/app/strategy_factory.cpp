#include "strategy_factory.h"

#include <algorithm>
#include <stdexcept>

#include "common/types.h"
#ifdef TOYQUANT_LEGACY_L1
#include "lines/legacy/l1_market_maker.h"
#endif
#include "exchange/iteration_policy.h"
#include "strategy/maker/active_l2_market_maker.h"
#include "strategy/execution/execution_l2.h"
#include "strategy/maker/legacy/inventory_aware_l2_market_maker.h"
#include "strategy/maker/l2_market_maker_base.h"
#include "strategy/signal/trend_l2.h"
#include "strategy/maker/legacy/baseline_market_makers.h"

namespace
{
L2MarketMakerBaseConfig make_flow_l2_config(uint64_t order_size, double tick_size,
                                        int64_t inventory_limit, double base_spread,
                                        uint64_t refresh_price_ticks)
{
    return L2MarketMakerBaseConfig{
        .risk = {
            .inventory_limit = inventory_limit,
        },
        .quote = {
            .order_size = order_size,
            .base_spread = base_spread,
            .tick_size = tick_size,
            .refresh_price_ticks = refresh_price_ticks,
            .max_quote_age = 50,
        },
        .signal = {
            .signal_mode = L2SignalMode::Flow,
            .imbalance_shift = 2.0 * tick_size,
            .trade_imbalance_shift = tick_size,
            // These are the strategies that had the flow guards before the switch
            // was made explicit, so this sets exactly the old set.
            .flow_guard = true,
            .trade_window = 16ULL,
            .toxicity_flow_threshold = 0.65,
        },
    };
}

namespace
{
// The I1/I2/I3 policy block and the contract conversion the target-notional and budget arithmetic need. Every field
// is off/zero by default, so a run that names none of the flags keeps the old quoting path; the instrument's units per
// contract (contract_size * quantity_scale) and lot are set for every L2 maker so the contract math is one place.
void apply_iteration_policy(L2MarketMakerBaseConfig& base, const InstrumentSpec* instrument,
                            const StrategyFactoryConfig& config)
{
    base.policy = iteration::PolicyConfig{
        .delta0_spread = config.delta0_spread,
        .target_notional_usd = config.target_notional_usd,
        .own_share_cap = config.own_share_cap,
        .q_med_window_sec = config.q_med_window_sec,
        .usd_cap_k = config.usd_cap_k,
        .skew_curve = config.skew_curve == "convex" ? iteration::SkewCurve::Convex
                      : config.skew_curve == "stepped" ? iteration::SkewCurve::Stepped
                                                       : iteration::SkewCurve::Linear,
        .skew_power = config.skew_power,
        .skew_knee_frac = config.skew_knee_frac,
        .l5_guard = config.l5_guard,
        .l5_margin_bps = config.l5_margin_bps,
        .l5_capture_ticks = config.l5_capture_ticks,
        .dyn_budget = config.dyn_budget,
        .dyn_budget_vol_ref_bps = config.dyn_budget_vol_ref_bps,
        .dyn_budget_lo = config.dyn_budget_lo,
        .dyn_budget_hi = config.dyn_budget_hi,
        .dyn_budget_activate_inventory = config.dyn_budget_activate_inventory,
        .dyn_budget_activate_inv_frac = config.dyn_budget_activate_inv_frac,
        .dyn_budget_keep_skew_at_l0 = config.dyn_budget_keep_skew_at_l0};
    base.quote.units_per_contract =
        instrument ? instrument->contract_size * static_cast<double>(instrument->quantity_scale) : 1.0;
    base.quote.lot_size = instrument ? std::max<uint64_t>(1, instrument->lot_size) : 1;
    base.quote.contract_size = instrument ? instrument->contract_size : 1.0;
}
}  // namespace

ActiveL2MarketMakerConfig make_active_l2_config(const L2MarketMakerBaseConfig& base)
{
    // The halt threshold sits on a speed that this feed's view gaps dominate, so it is left at the
    // value the 200,000-row window was recorded with. See the note on the field in
    // active_l2_market_maker.h: making the threshold mean a tick range over a fixed window is a
    // behaviour change to a risk control and is documented as a known gap instead of being half done.
    return ActiveL2MarketMakerConfig{
        .base = base, .volatility_alpha = 0.25, .pause_after_ticks_per_second = 9.0,
        .warmup_trades = 16, .warmup_views = 2};
}
}  // namespace

std::unique_ptr<Strategy> make_strategy(const std::string& strategy_name,
                                        const StrategyFactoryConfig& config)
{
    // Bound by name rather than spelled config.* at every use, so the body below reads exactly as it did
    // when these were parameters. What changed is that a caller can no longer pass them in the wrong
    // order without naming the wrong field.
    const InstrumentSpec* instrument = config.instrument;
    const uint64_t order_size_override = config.order_size_override;
    const int64_t inventory_limit_override = config.inventory_limit_override;
    const double base_spread_ticks_override = config.base_spread_ticks_override;
    const uint64_t refresh_price_ticks_override = config.refresh_price_ticks_override;
#ifdef TOYQUANT_LEGACY_L1
    // The frozen L1 line's own settings. A run that names one of its strategies reads them; nothing else does, and a
    // build without the line does not compile them at all.
    const FlowAwareMarketMakerConfig& flow_config = config.l1.flow_config;
    const double l1_risk_threshold = config.l1.risk_threshold;
    const double l1_stress_spread_multiplier = config.l1.stress_spread_multiplier;
    const double l1_minimum_stress_quantity_ratio = config.l1.minimum_stress_quantity_ratio;
    const double l1_fee_spread_multiplier = config.l1.fee_spread_multiplier;
#endif

    const uint64_t derived_order_size =
        instrument ? std::max(instrument->min_order_quantity, instrument->quantity_scale / 1000)
                   : 100;
    const uint64_t order_size = order_size_override > 0 ? order_size_override : derived_order_size;
    const double tick_size = instrument ? instrument->tick_size : PRICE_TICK_SIZE;
    const double default_spread = instrument ? 2.0 * instrument->tick_size : 0.000003;
    const double spread = base_spread_ticks_override > 0.0
                              ? base_spread_ticks_override * tick_size
                              : default_spread;

    if (strategy_name == "naive")
        return std::make_unique<NaiveMarketMaker>(order_size, spread, tick_size);

    const int64_t derived_inventory_limit =
        instrument ? std::max<int64_t>(1, static_cast<int64_t>(instrument->quantity_scale / 10))
                   : 1000;
    const int64_t inventory_limit =
        inventory_limit_override != 0 ? inventory_limit_override : derived_inventory_limit;
#ifdef TOYQUANT_LEGACY_L1
    if (strategy_name == "passive_l1")
        return std::make_unique<PassiveL1MarketMaker>(order_size, spread, inventory_limit,
                                                      tick_size);
    if (strategy_name == "inventory_aware_l1")
        return std::make_unique<InventoryAwareL1MarketMaker>(order_size, spread, inventory_limit,
                                                            tick_size);
    if (strategy_name == "flow_aware_l1")
        return std::make_unique<FlowAwareL1MarketMaker>(order_size, spread, inventory_limit,
                                                       tick_size, 20, 0.5, flow_config);
    if (strategy_name == "active_l1")
        return std::make_unique<ActiveL1MarketMaker>(order_size, spread, inventory_limit,
                                                     tick_size);
#else
    if (strategy_name == "passive_l1" || strategy_name == "inventory_aware_l1" ||
        strategy_name == "flow_aware_l1" || strategy_name == "active_l1")
        throw std::invalid_argument("the legacy L1 line is not built; configure with -DBUILD_LEGACY_L1=ON");
#endif
    if (strategy_name == "inventory_aware_l2")
    {
        auto base_config =
            make_flow_l2_config(order_size, tick_size, inventory_limit, spread,
                                refresh_price_ticks_override > 0 ? refresh_price_ticks_override
                                                                : 2);
        base_config.quote.min_order_quantity = instrument ? instrument->min_order_quantity : 1;
        base_config.risk.flatten_band_units = config.flatten_band_units;
        // The same fee terms the active strategy is given, so a comparison of the two is a comparison of the
        // inventory shift rather than of the shift plus a gate one of them has and the other does not.
        base_config.quote.maker_fee_rate = instrument ? instrument->maker_fee_rate : 0.0;
        base_config.quote.fee_per_unit = instrument ? instrument->fee_per_share : 0.0;
        base_config.quote.multiplier = instrument ? instrument->multiplier : 1.0;
        base_config.quote.edge_cover_ticks = config.edge_cover_ticks_override;
        base_config.quote.min_spread_ticks = config.min_spread_ticks_override;
        base_config.quote.max_spread_ticks = config.max_spread_ticks_override;
        base_config.quote.markout_cover = config.markout_cover;
        base_config.quote.advance_debounce_ms = config.advance_debounce_ms;
        base_config.risk.close_side_ticks = config.close_side_ticks_override;
        base_config.risk.close_floor_ticks = config.close_floor_ticks_override;
        base_config.risk.close_floor_frac = config.close_floor_frac_override;
        base_config.risk.exit_size_frac = config.exit_size_frac_override;
        base_config.risk.exit_state_ticks = config.exit_state_ticks_override;
        base_config.risk.exit_state_frac = config.exit_state_frac_override;
        base_config.risk.entry_widen_ticks = config.entry_widen_ticks_override;
        base_config.risk.entry_widen_frac = config.entry_widen_frac_override;
        base_config.risk.state_routed_exit = config.state_routed_exit;
        base_config.risk.state_routed_no_taker = config.state_routed_no_taker;
        base_config.quote.extra_layers = config.extra_layers;
        base_config.quote.base_spread_bps = config.base_spread_bps;
        base_config.risk.onesided_inventory_frac = config.onesided_inventory_frac;
        base_config.risk.layer_gate_pos_frac = config.layer_gate_pos_frac;
        base_config.risk.aging_add_stop_s = config.aging_add_stop_s;
        base_config.risk.aging_add_stop_mode = config.aging_add_stop_mode;
        base_config.risk.aging_walk_s = config.aging_walk_s;
        base_config.risk.aging_taker_s = config.aging_taker_s;
        base_config.risk.aging_taker_slice_ct = config.aging_taker_slice_ct;
        base_config.risk.clip_taper_p = config.clip_taper_p;
        base_config.risk.aging_add_stop_min_adverse_bps = config.aging_add_stop_min_adverse_bps;
        base_config.risk.aging_add_stop_diffusion_k = config.aging_add_stop_diffusion_k;
        base_config.risk.aging_add_stop_min_s = config.aging_add_stop_min_s;
        base_config.risk.aging_add_stop_max_s = config.aging_add_stop_max_s;
        base_config.risk.aging_add_stop_tick_scale = config.aging_add_stop_tick_scale;
        base_config.risk.aging_add_stop_clock = config.aging_add_stop_clock;
        base_config.risk.aging_budget_u_s = config.aging_budget_u_s;
        base_config.risk.aging_budget_taper_p = config.aging_budget_taper_p;
        base_config.risk.aging_budget_taper_min = config.aging_budget_taper_min;
        base_config.risk.aging_budget_clock = config.aging_budget_clock;
        base_config.risk.aging_budget_tick_scale = config.aging_budget_tick_scale;
        base_config.risk.aging_activity_short_s = config.aging_activity_short_s;
        base_config.risk.aging_activity_median_s = config.aging_activity_median_s;
        base_config.risk.aging_activity_lo = config.aging_activity_lo;
        base_config.risk.aging_activity_hi = config.aging_activity_hi;
        base_config.risk.state_taker_u_safe = config.state_taker_u_safe;
        base_config.risk.state_taker_t = config.state_taker_t;
        base_config.risk.state_taker_slice_frac = config.state_taker_slice_frac;
        base_config.risk.state_taker_walk_ticks = config.state_taker_walk_ticks;
        base_config.risk.state_taker_passive_ticks = config.state_taker_passive_ticks;
        base_config.risk.state_taker_rv_mult = config.state_taker_rv_mult;
        base_config.risk.state_taker_move_ticks = config.state_taker_move_ticks;
        base_config.risk.state_taker_move_window_s = config.state_taker_move_window_s;
        base_config.risk.state_taker_adverse_bps = config.state_taker_adverse_bps;
        base_config.risk.state_taker_episode_ticks = config.state_taker_episode_ticks;
        base_config.risk.state_taker_post_trough_bps = config.state_taker_post_trough_bps;
        base_config.risk.state_taker_post_trough_ring_s = config.state_taker_post_trough_ring_s;
        base_config.risk.state_taker_post_trough_low_ticks = config.state_taker_post_trough_low_ticks;
        base_config.risk.state_taker_post_trough_break_bps = config.state_taker_post_trough_break_bps;
        base_config.risk.state_taker_post_trough_crash_bps = config.state_taker_post_trough_crash_bps;
        base_config.risk.state_taker_post_trough_adverse_bps = config.state_taker_post_trough_adverse_bps;
        base_config.risk.state_taker_post_trough_deep_bps = config.state_taker_post_trough_deep_bps;
        base_config.risk.state_taker_post_trough_reentry_block = config.state_taker_post_trough_reentry_block;
        base_config.risk.state_taker_dim_k1 = config.state_taker_dim_k1;
        base_config.risk.state_taker_dim_budget_usd = config.state_taker_dim_budget_usd;
        base_config.risk.state_taker_dim_budget_deep_ratio = config.state_taker_dim_budget_deep_ratio;
        base_config.risk.state_taker_dim_k2 = config.state_taker_dim_k2;
        base_config.risk.state_taker_dim_k3 = config.state_taker_dim_k3;
        base_config.risk.state_taker_dim_floor = config.state_taker_dim_floor;
        base_config.risk.state_taker_dim_bounce_k = config.state_taker_dim_bounce_k;
        base_config.risk.state_taker_dim_unlock_ratio = config.state_taker_dim_unlock_ratio;
        base_config.risk.state_taker_dim_sigma_rolling_min = config.state_taker_dim_sigma_rolling_min;
        base_config.risk.state_taker_dim_sigma_local_min = config.state_taker_dim_sigma_local_min;
        base_config.risk.state_taker_dim_band_min = config.state_taker_dim_band_min;
        base_config.risk.layer_frac = config.layer_frac;
        base_config.risk.close_give_ct_on = config.close_give_ct_on;
        base_config.risk.close_give_ct_off = config.close_give_ct_off;
        base_config.risk.close_give_ticks = config.close_give_ticks;
        base_config.risk.cancel_adds_ct_on = config.cancel_adds_ct_on;
        base_config.risk.cancel_adds_ct_off = config.cancel_adds_ct_off;
        base_config.risk.high_price_short_cap_price = config.high_price_short_cap_price;
        base_config.risk.high_price_short_cap_frac = config.high_price_short_cap_frac;
        base_config.risk.high_price_short_cap_dwell_ms = config.high_price_short_cap_dwell_ms;
        base_config.risk.throttle_adverse_bps = config.throttle_adverse_bps;
        base_config.risk.throttle_units = config.throttle_units;
        base_config.quote.layer_step_bps = config.layer_step_bps;
        base_config.quote.amend_instead_of_cancel = config.amend_instead_of_cancel;
        if (config.amend_deadband_ticks > 0.0)
            base_config.quote.amend_deadband_ticks = config.amend_deadband_ticks;
        base_config.quote.amend_on_toxicity = config.amend_on_toxicity;
        if (config.toxicity_imbalance > 0.0) base_config.quote.toxicity_imbalance = config.toxicity_imbalance;
        // The wind-down reads a named session end, so a run that does not name one keeps both sides quoting: the strategy
        // has no way to infer the end of a replay it is inside.
        base_config.risk.wind_down_skew_minutes = config.wind_down_skew_minutes;
        base_config.risk.wind_down_end_minute = config.wind_down_end_minute;
        if (config.wind_down_skew_ticks > 0.0)
            base_config.risk.wind_down_skew_ticks = config.wind_down_skew_ticks;
        // The condition: a tail marked in our favour is left to settle, so the skew only starts when it is against us.
        base_config.risk.wind_down_adverse_bps = config.wind_down_adverse_bps;
        // The hold-timer: the age ceiling and the closing-side walk.
        base_config.risk.max_hold_seconds = config.max_hold_seconds;
        if (config.hold_skew_ticks > 0.0)
            base_config.risk.hold_skew_ticks = config.hold_skew_ticks;
        // The time-decaying skew: its size and the clock it counts down from, zero when the run names neither.
        base_config.risk.as_skew_bps = config.as_skew_bps;
        base_config.risk.as_skew_ticks = config.as_skew_ticks;
        base_config.risk.session_start_minute = config.session_start_minute;
        base_config.risk.linear_skew_off = config.linear_skew_off;
        // The depth cap: a size the book can absorb, and its rungs.
        base_config.quote.max_depth_ratio = config.max_depth_ratio;
        if (config.depth_ladder_max > 0) base_config.quote.depth_ladder_max = config.depth_ladder_max;
        apply_iteration_policy(base_config, instrument, config);
        return std::make_unique<InventoryAwareL2MarketMaker>(
            InventoryAwareL2MarketMakerConfig{.base = base_config,
                                               .inventory_limit = inventory_limit,
                                               .max_inventory_shift_ticks =
                                                   config.inventory_shift_ticks_override > 0.0
                                                       ? config.inventory_shift_ticks_override
                                                       : 2.0});
    }
    if (strategy_name == "active_l2" || strategy_name == "adaptive_l2")
    {
        auto base_config =
            make_flow_l2_config(order_size, tick_size, inventory_limit, spread,
                                refresh_price_ticks_override > 0 ? refresh_price_ticks_override
                                                                : 2);
        base_config.quote.min_order_quantity = instrument ? instrument->min_order_quantity : 1;
        base_config.risk.skew_limit = config.skew_limit;
        base_config.risk.reduce_only_exit = config.reduce_only_exit;
        // The reference price: the flow config is the production default; the flag selects one of the other three
        // signal modes on the same base configuration, so the arms differ only in the fair price.
        if (config.signal_mode == "baseline") base_config.signal.signal_mode = L2SignalMode::Baseline;
        else if (config.signal_mode == "depth") base_config.signal.signal_mode = L2SignalMode::Depth;
        else if (config.signal_mode == "micro") base_config.signal.signal_mode = L2SignalMode::Micro;
        else if (config.signal_mode == "depth_noguard") base_config.signal.signal_mode = L2SignalMode::Depth;
        base_config.signal.imbalance_shift_bps = config.depth_shift_bps;
        base_config.signal.inventory_tier_frac = config.inventory_tier_frac;
        base_config.signal.inventory_tier_bps = config.inventory_tier_bps;
        base_config.signal.wall_gate_ms = config.wall_gate_ms;
        base_config.signal.wall_gate_binary = config.wall_gate_binary;
        base_config.signal.wall_gate_norm_raw = config.wall_gate_norm_raw;
        if (config.single_sided_enter > 0.0) base_config.signal.single_sided_enter = config.single_sided_enter;
        if (config.single_sided_exit > 0.0) base_config.signal.single_sided_exit = config.single_sided_exit;
        if (config.hawkes_tau_ms > 0.0) base_config.signal.hawkes_tau_ms = config.hawkes_tau_ms;
        if (config.hawkes_ratio > 0.0) base_config.signal.hawkes_ratio = config.hawkes_ratio;
        if (config.hawkes_move_bps > 0.0) base_config.signal.hawkes_move_bps = config.hawkes_move_bps;
        if (config.hawkes_hold_ms > 0) base_config.signal.hawkes_hold_ms = config.hawkes_hold_ms;
        if (config.obi_adverse_threshold > 0.0)
        {
            base_config.signal.obi_adverse_threshold = config.obi_adverse_threshold;
            base_config.signal.obi_adverse_ticks = config.obi_adverse_ticks;
        }
        // The B5 imbalance guard's threshold; zero leaves the guard off and every recorded run unchanged.
        if (config.obi_cancel_threshold > 0.0)
            base_config.signal.obi_cancel_threshold = config.obi_cancel_threshold;
        base_config.signal.flow_guard = config.flow_guard;
        // The live candidate's mode: the depth head with the flow guards off. The mode is a whole arm, so it sets the
        // guard after the flag (the mode wins when both name the guard); the replay's separate arms are the
        // `--signal-mode=depth --flow-guard=off` pair, which the smoke holds to the same result.
        if (config.signal_mode == "depth_noguard") base_config.signal.flow_guard = false;
        if (config.trade_window > 0) base_config.signal.trade_window = config.trade_window;
        if (config.toxicity_flow_threshold > 0.0)
            base_config.signal.toxicity_flow_threshold = config.toxicity_flow_threshold;
        // The decision layer's expected-value gate lives on the strategy, so it is set here where the
        // instrument's fee schedule is in scope. A zero override leaves it off.
        base_config.quote.maker_fee_rate = instrument ? instrument->maker_fee_rate : 0.0;
        // The commission and the multiplier travel with the fee rate, because the gate has to see the whole
        // fee: a market billed per share or per contract has a zero rate, and a gate that only knew the rate
        // would treat it as free. Both default to the values that leave the arithmetic unchanged.
        base_config.quote.fee_per_unit = instrument ? instrument->fee_per_share : 0.0;
        base_config.quote.multiplier = instrument ? instrument->multiplier : 1.0;
        base_config.quote.edge_cover_ticks = config.edge_cover_ticks_override;
        base_config.quote.min_spread_ticks = config.min_spread_ticks_override;
        base_config.quote.max_spread_ticks = config.max_spread_ticks_override;
        base_config.quote.markout_cover = config.markout_cover;
        base_config.quote.advance_debounce_ms = config.advance_debounce_ms;
        base_config.risk.close_side_ticks = config.close_side_ticks_override;
        base_config.risk.close_floor_ticks = config.close_floor_ticks_override;
        base_config.risk.close_floor_frac = config.close_floor_frac_override;
        base_config.risk.exit_size_frac = config.exit_size_frac_override;
        base_config.risk.exit_state_ticks = config.exit_state_ticks_override;
        base_config.risk.exit_state_frac = config.exit_state_frac_override;
        base_config.risk.entry_widen_ticks = config.entry_widen_ticks_override;
        base_config.risk.entry_widen_frac = config.entry_widen_frac_override;
        base_config.risk.state_routed_exit = config.state_routed_exit;
        base_config.risk.state_routed_no_taker = config.state_routed_no_taker;
        base_config.quote.extra_layers = config.extra_layers;
        base_config.quote.base_spread_bps = config.base_spread_bps;
        base_config.risk.onesided_inventory_frac = config.onesided_inventory_frac;
        base_config.risk.layer_gate_pos_frac = config.layer_gate_pos_frac;
        base_config.risk.aging_add_stop_s = config.aging_add_stop_s;
        base_config.risk.aging_add_stop_mode = config.aging_add_stop_mode;
        base_config.risk.aging_walk_s = config.aging_walk_s;
        base_config.risk.aging_taker_s = config.aging_taker_s;
        base_config.risk.aging_taker_slice_ct = config.aging_taker_slice_ct;
        base_config.risk.clip_taper_p = config.clip_taper_p;
        base_config.risk.aging_add_stop_min_adverse_bps = config.aging_add_stop_min_adverse_bps;
        base_config.risk.aging_add_stop_diffusion_k = config.aging_add_stop_diffusion_k;
        base_config.risk.aging_add_stop_min_s = config.aging_add_stop_min_s;
        base_config.risk.aging_add_stop_max_s = config.aging_add_stop_max_s;
        base_config.risk.aging_add_stop_tick_scale = config.aging_add_stop_tick_scale;
        base_config.risk.aging_add_stop_clock = config.aging_add_stop_clock;
        base_config.risk.aging_budget_u_s = config.aging_budget_u_s;
        base_config.risk.aging_budget_taper_p = config.aging_budget_taper_p;
        base_config.risk.aging_budget_taper_min = config.aging_budget_taper_min;
        base_config.risk.aging_budget_clock = config.aging_budget_clock;
        base_config.risk.aging_budget_tick_scale = config.aging_budget_tick_scale;
        base_config.risk.aging_activity_short_s = config.aging_activity_short_s;
        base_config.risk.aging_activity_median_s = config.aging_activity_median_s;
        base_config.risk.aging_activity_lo = config.aging_activity_lo;
        base_config.risk.aging_activity_hi = config.aging_activity_hi;
        base_config.risk.state_taker_u_safe = config.state_taker_u_safe;
        base_config.risk.state_taker_t = config.state_taker_t;
        base_config.risk.state_taker_slice_frac = config.state_taker_slice_frac;
        base_config.risk.state_taker_walk_ticks = config.state_taker_walk_ticks;
        base_config.risk.state_taker_passive_ticks = config.state_taker_passive_ticks;
        base_config.risk.state_taker_rv_mult = config.state_taker_rv_mult;
        base_config.risk.state_taker_move_ticks = config.state_taker_move_ticks;
        base_config.risk.state_taker_move_window_s = config.state_taker_move_window_s;
        base_config.risk.state_taker_adverse_bps = config.state_taker_adverse_bps;
        base_config.risk.state_taker_episode_ticks = config.state_taker_episode_ticks;
        base_config.risk.state_taker_post_trough_bps = config.state_taker_post_trough_bps;
        base_config.risk.state_taker_post_trough_ring_s = config.state_taker_post_trough_ring_s;
        base_config.risk.state_taker_post_trough_low_ticks = config.state_taker_post_trough_low_ticks;
        base_config.risk.state_taker_post_trough_break_bps = config.state_taker_post_trough_break_bps;
        base_config.risk.state_taker_post_trough_crash_bps = config.state_taker_post_trough_crash_bps;
        base_config.risk.state_taker_post_trough_adverse_bps = config.state_taker_post_trough_adverse_bps;
        base_config.risk.state_taker_post_trough_deep_bps = config.state_taker_post_trough_deep_bps;
        base_config.risk.state_taker_post_trough_reentry_block = config.state_taker_post_trough_reentry_block;
        base_config.risk.state_taker_dim_k1 = config.state_taker_dim_k1;
        base_config.risk.state_taker_dim_budget_usd = config.state_taker_dim_budget_usd;
        base_config.risk.state_taker_dim_budget_deep_ratio = config.state_taker_dim_budget_deep_ratio;
        base_config.risk.state_taker_dim_k2 = config.state_taker_dim_k2;
        base_config.risk.state_taker_dim_k3 = config.state_taker_dim_k3;
        base_config.risk.state_taker_dim_floor = config.state_taker_dim_floor;
        base_config.risk.state_taker_dim_bounce_k = config.state_taker_dim_bounce_k;
        base_config.risk.state_taker_dim_unlock_ratio = config.state_taker_dim_unlock_ratio;
        base_config.risk.state_taker_dim_sigma_rolling_min = config.state_taker_dim_sigma_rolling_min;
        base_config.risk.state_taker_dim_sigma_local_min = config.state_taker_dim_sigma_local_min;
        base_config.risk.state_taker_dim_band_min = config.state_taker_dim_band_min;
        base_config.risk.layer_frac = config.layer_frac;
        base_config.risk.close_give_ct_on = config.close_give_ct_on;
        base_config.risk.close_give_ct_off = config.close_give_ct_off;
        base_config.risk.close_give_ticks = config.close_give_ticks;
        base_config.risk.cancel_adds_ct_on = config.cancel_adds_ct_on;
        base_config.risk.cancel_adds_ct_off = config.cancel_adds_ct_off;
        base_config.risk.high_price_short_cap_price = config.high_price_short_cap_price;
        base_config.risk.high_price_short_cap_frac = config.high_price_short_cap_frac;
        base_config.risk.high_price_short_cap_dwell_ms = config.high_price_short_cap_dwell_ms;
        base_config.risk.throttle_adverse_bps = config.throttle_adverse_bps;
        base_config.risk.throttle_units = config.throttle_units;
        base_config.quote.layer_step_bps = config.layer_step_bps;
        base_config.quote.amend_instead_of_cancel = config.amend_instead_of_cancel;
        // A zero leaves the strategy's own 2.0, so a run that does not ask for a deadband reads exactly what it did
        // before the flag existed.
        if (config.amend_deadband_ticks > 0.0)
            base_config.quote.amend_deadband_ticks = config.amend_deadband_ticks;
        // The state switch and the wind-down: both off unless the run names them, and both refused on a strategy that
        // does not carry their decision layer (app_config's own validation).
        base_config.quote.amend_on_toxicity = config.amend_on_toxicity;
        if (config.toxicity_imbalance > 0.0) base_config.quote.toxicity_imbalance = config.toxicity_imbalance;
        base_config.risk.wind_down_skew_minutes = config.wind_down_skew_minutes;
        base_config.risk.wind_down_end_minute = config.wind_down_end_minute;
        if (config.wind_down_skew_ticks > 0.0)
            base_config.risk.wind_down_skew_ticks = config.wind_down_skew_ticks;
        // The condition: a tail marked in our favour is left to settle, so the skew only starts when it is against us.
        base_config.risk.wind_down_adverse_bps = config.wind_down_adverse_bps;
        // The hold-timer: the age ceiling and the closing-side walk.
        base_config.risk.max_hold_seconds = config.max_hold_seconds;
        if (config.hold_skew_ticks > 0.0)
            base_config.risk.hold_skew_ticks = config.hold_skew_ticks;
        // The time-decaying skew: its size and the clock it counts down from, zero when the run names neither.
        base_config.risk.as_skew_bps = config.as_skew_bps;
        base_config.risk.as_skew_ticks = config.as_skew_ticks;
        base_config.risk.session_start_minute = config.session_start_minute;
        base_config.risk.linear_skew_off = config.linear_skew_off;
        // The depth cap: no rung larger than a share of the displayed touch size, and a ladder for a larger quote.
        base_config.quote.max_depth_ratio = config.max_depth_ratio;
        if (config.depth_ladder_max > 0) base_config.quote.depth_ladder_max = config.depth_ladder_max;
        base_config.risk.flatten_band_units = config.flatten_band_units;
        base_config.risk.reduce_only_offset_ticks = config.reduce_only_offset_ticks;
        base_config.risk.reduce_only_taker_after_s = config.reduce_only_taker_after_s;
        base_config.risk.as_skew_steady = config.as_skew_steady;
        base_config.risk.as_skew_vol_scale_ref = config.as_skew_vol_scale_ref;
        base_config.risk.as_skew_inward_round = config.as_skew_inward_round;
        apply_iteration_policy(base_config, instrument, config);
        auto active_config = make_active_l2_config(base_config);
        active_config.depth_depletion_pct = config.depth_depletion_pct;
        active_config.depth_depletion_ticks = config.depth_depletion_ticks;
        active_config.depth_depletion_ttl_ms = config.depth_depletion_ttl_ms;
        // NES signal-lab Experiment A (replay-only, default off): every field is zero/false unless named, so a run
        // that does not ask for the plugin keeps the recorded path exactly.
        active_config.flow_imbalance_window_ms = config.flow_imbalance_window_ms;
        active_config.flow_imbalance_enter = config.flow_imbalance_enter;
        active_config.flow_imbalance_exit = config.flow_imbalance_exit;
        active_config.flow_imbalance_widen_ticks = config.flow_imbalance_widen_ticks;
        active_config.flow_imbalance_hold_ms = config.flow_imbalance_hold_ms;
        active_config.flow_imbalance_depth_pct = config.flow_imbalance_depth_pct;
        active_config.flow_imbalance_depth_and = config.flow_imbalance_depth_and;
        active_config.ml_toxicity_quantile = config.ml_toxicity_quantile;
        active_config.ml_toxicity_ticks = config.ml_toxicity_ticks;
        active_config.ml_toxicity_ttl_ms = config.ml_toxicity_ttl_ms;
        active_config.ml_toxicity_per_view = config.ml_toxicity_per_view;
        active_config.ml_toxicity_inventory_frac = config.ml_toxicity_inventory_frac;
        active_config.ml_toxicity_model = config.ml_toxicity_model;
        active_config.ml_feature_sink = config.ml_feature_sink;
        active_config.ml_toxicity_band_lo_pct = config.ml_toxicity_band_lo_pct;
        active_config.ml_toxicity_band_hi_pct = config.ml_toxicity_band_hi_pct;
        active_config.ml_toxicity_extreme_taker = config.ml_toxicity_extreme_taker;
        active_config.ml_flat_model = config.ml_flat_model;
        // The inventory-scaled clip: the band table, empty (off) unless the run named it.
        active_config.volume_skew = config.volume_skew;
        // A zero leaves the strategy's own threshold, so a run that does not ask for the halt to move is unchanged.
        if (config.pause_ticks_per_second > 0.0)
            active_config.pause_after_ticks_per_second = config.pause_ticks_per_second;
        // The other ruler, when the run named it: the parser refuses a command line that names both, so this is the only
        // one above zero and the strategy's `halted_by_speed` reads it instead of the tick form.
        if (config.pause_bps_per_second > 0.0)
            active_config.pause_after_bps_per_second = config.pause_bps_per_second;
        active_config.jump_window_ms = config.jump_window_ms;
        active_config.jump_ticks = config.jump_ticks;
        active_config.jump_bps = config.jump_bps;
        active_config.jump_bps_per_tick = config.jump_bps_per_tick;
        active_config.jump_cooldown_ms = config.jump_cooldown_ms;
        active_config.jump_directional = config.jump_directional;
        active_config.jump_safe_reprice = config.jump_safe_reprice;
        return std::make_unique<ActiveL2MarketMaker>(active_config);
    }
    if (strategy_name == "execution_l2")
    {
        // The execution line: a parent order and a schedule, with no direction of its own. The parent arrives
        // from the run's configuration because on a desk it arrives from a client; nothing here decides to
        // trade, which is what makes the cost it reports a fact about the venue rather than about a signal.
        // The tick travels with it because the follow's deadband is in ticks, and `--amend-deadband-ticks` is the one
        // flag both lines read: 0 leaves each line's own default, which is 2.0 for the maker's retreat and 1.0 here.
        return std::make_unique<ExecutionL2Strategy>(
            ExecutionL2Config{.side = config.execution.side,
                              .quantity = config.execution.quantity,
                              .horizon_us = config.execution.horizon_us,
                              .algo = config.execution.algo,
                              .slices = config.execution.slices,
                              .participation = config.execution.participation,
                              .post_first = config.execution.post_first,
                              .post_timeout_us = config.execution.post_timeout_us,
                              .amend_instead_of_cancel = config.amend_instead_of_cancel,
                              .amend_deadband_ticks = config.amend_deadband_ticks > 0.0
                                                           ? config.amend_deadband_ticks
                                                           : 1.0,
                              .tick_size = tick_size});
    }
    if (strategy_name == "trend_l2")
    {
        // The non-market-making line: a target position, not a quote. The inventory limit is the size a
        // full signal takes, and the order size is the clip it is built in.
        TrendL2Config trend_config{.order_size = order_size,
                                   .max_position = inventory_limit,
                                   .tick_size = tick_size};
        if (config.trend.set)
        {
            trend_config.fast_views = config.trend.fast_views;
            trend_config.slow_views = config.trend.slow_views;
            trend_config.entry_ticks = config.trend.entry_ticks;
            trend_config.exit_ticks = config.trend.exit_ticks;
            trend_config.stop_ticks = config.trend.stop_ticks;
            trend_config.exit_cooldown_views = config.trend.exit_cooldown_views;
            trend_config.max_holding_views = config.trend.max_holding_views;
        }
        trend_config.own_side_entry = config.trend_entry.own_side;
        trend_config.entry_improve_ticks = config.trend_entry.improve_ticks;
        trend_config.max_order_age_views = config.trend_entry.max_age_views;
        trend_config.entry_cooldown_views = config.trend_entry.cooldown_views;
        // The signal source: the recorded EWMA cross unless the run names the burst, whose shape is the run's or the
        // strategy's own.
        if (config.trend_signal_burst) trend_config.signal_source = TrendL2Config::SignalSource::Burst;
        if (config.trend_burst_ticks > 0.0) trend_config.burst_ticks = config.trend_burst_ticks;
        if (config.trend_burst_window_ms > 0) trend_config.burst_window_ms = config.trend_burst_window_ms;
        if (config.trend_burst_obi > 0.0) trend_config.obi_threshold = config.trend_burst_obi;
        if (config.trend_burst_hold_views > 0) trend_config.burst_hold_views = config.trend_burst_hold_views;
        return std::make_unique<TrendL2Strategy>(trend_config);
    }
    if (strategy_name == "l2" || strategy_name == "passive_l2" ||
        strategy_name == "flow_aware_l2" || strategy_name == "l2_depth" ||
        strategy_name == "l2_baseline" || strategy_name == "l2_micro" ||
        strategy_name == "l2_flow" || strategy_name == "l2_onesided")
    {
        L2SignalMode signal_mode = L2SignalMode::Flow;
        if (strategy_name == "passive_l2" || strategy_name == "l2_baseline")
            signal_mode = L2SignalMode::Baseline;
        if (strategy_name == "l2_depth") signal_mode = L2SignalMode::Depth;
        if (strategy_name == "l2_micro") signal_mode = L2SignalMode::Micro;
        const bool one_sided = strategy_name == "l2_onesided";
        const bool public_flow_strategy = strategy_name == "l2" || strategy_name == "flow_aware_l2";
        if (public_flow_strategy)
        {
            auto base_config =
                make_flow_l2_config(order_size, tick_size, inventory_limit, spread,
                                    refresh_price_ticks_override > 0 ? refresh_price_ticks_override
                                                                    : 2);
            base_config.quote.min_order_quantity = instrument ? instrument->min_order_quantity : 1;
            base_config.risk.skew_limit = config.skew_limit;
            base_config.risk.reduce_only_exit = config.reduce_only_exit;
            return std::make_unique<L2MarketMakerBase>(base_config);
        }
        // The flow strategies returned above through make_flow_l2_config, so the ternaries that used to
        // sit on these values could never take their flow branch. They are spelled out now, which is
        // also what makes the difference between the two configurations readable.
        auto base_config = L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = inventory_limit,
                .skew_limit = config.skew_limit,
                .flatten_band_units = config.flatten_band_units,
                .reduce_only_exit = config.reduce_only_exit,
            },
            .quote = {
                .order_size = order_size,
                .min_order_quantity = instrument ? instrument->min_order_quantity : 1,
                .base_spread = spread,
                .tick_size = tick_size,
                .refresh_price_ticks = refresh_price_ticks_override > 0 ? refresh_price_ticks_override
                                                                   : 1,
                .max_quote_age = 20,
            },
            .signal = {
                .signal_mode = signal_mode,
                .imbalance_shift = 2.0 * tick_size,
                .trade_imbalance_shift = tick_size,
                .trade_window = 32,
                .toxicity_flow_threshold = 2.0,
                .weak_flow_threshold = 0.9,
                .weak_flow_quote_scale = 0.5,
                .weak_flow_spread_shift_ticks = 1.0,
                .single_sided_enter = one_sided ? 0.5 : 0.0,
                .single_sided_exit = one_sided ? 0.2 : 0.0,
            },
        };
        apply_iteration_policy(base_config, instrument, config);
        return std::make_unique<L2MarketMakerBase>(base_config);
    }
#ifdef TOYQUANT_LEGACY_L1
    if (strategy_name == "l1")
    {
        L1MarketMakerConfig config;
        config.order_size = order_size;
        config.base_spread = spread;
        config.inventory_limit = inventory_limit;
        config.tick_size = tick_size;
        config.inventory_risk_threshold = l1_risk_threshold;
        config.stress_spread_multiplier = l1_stress_spread_multiplier;
        config.minimum_stress_quantity_ratio = l1_minimum_stress_quantity_ratio;
        config.fee_spread_multiplier = l1_fee_spread_multiplier;
        return std::make_unique<L1MarketMaker>(config);
    }
#else
    if (strategy_name == "l1")
        throw std::invalid_argument("the legacy L1 line is not built; configure with -DBUILD_LEGACY_L1=ON");
#endif

    if (strategy_name == "optimized")
        return std::make_unique<OptimizedMarketMaker>(order_size, spread, inventory_limit,
                                                      tick_size);

    // No silent fallback. An unknown name used to land on the default maker, so a typo or a
    // benchmark passing a name app_config does not know produced a run that looked successful while
    // measuring a strategy nobody asked for. app_config validates the name before this point; this
    // keeps every other caller honest too.
    throw std::invalid_argument("unknown strategy name: " + strategy_name);
}
