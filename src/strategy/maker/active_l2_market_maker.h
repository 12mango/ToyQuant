#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "strategy/decouple/plugins.h"
#include "strategy/decouple/risk_guardrails.h"
#include "strategy/maker/l2_market_maker_base.h"
#include "strategy/maker/ml_toxicity_flat_model.h"
#include "strategy/maker/ml_toxicity_model.h"
#include "strategy/lead_signal.h"
#include "strategy/maker/ml_toxicity_model_s2.h"

struct ActiveL2MarketMakerConfig
{
    L2MarketMakerBaseConfig base;
    double volatility_alpha{0.25};
    // The halt compares this against a mid-price speed in ticks per second, but that speed is not
    // usable at this feed rate: view gaps here range from microseconds to hundreds of milliseconds, so
    // a speed built from a discrete tick move measures the gap distribution rather than the market, and
    // `min_elapsed_seconds` below dominates the result. Measured: with the effective threshold at 9.0
    // the halt fires 46 times in the 200,000-row window, at 50.0 it fires 246 times, and every value
    // from 1.0 to 50.0 lands in the same place. The threshold that would mean something is a tick range
    // over a fixed time window, which is a behaviour change to a risk control -- and it was measured before
    // being built: over five days of half-hour slices both halves of the median lose money a fill and the
    // quiet half loses less, so a floor would remove the cheaper minutes and none is built
    // (`tools/study/slice_pnl.py`; the studies page has the run).
    double pause_after_ticks_per_second{9.0};
    // The same halt written on the price's own ruler: a speed in basis points a second, converted at the current mid.
    // 0 leaves the tick form above in charge, and the flag parser refuses a run that names both -- a run has to say which
    // ruler it was measured on. Why the second ruler exists: measured 2026-11-29, the live seat's 6 ticks a second is
    // 31.6 bps/s on UP (one tick at 0.19 is 5.26 bps), 9 bps/s on a contract whose tick is 1.5 bps (it halts on ordinary
    // noise) and 72 bps/s on a 12 bps tick (too late to help), so a threshold in ticks buys nothing that travels between
    // instruments. Registered as Tier 1 #10 in `docs/ROADMAP.md` with the bar that closes it.
    double pause_after_bps_per_second{0.0};
    // The floor that makes the speed above rate-dependent. See the note on the threshold.
    double min_elapsed_seconds{0.05};
    // The forced-flow cooldown, which is a different measurement from the speed above: a mid-price move of at least
    // `jump_ticks` inside `jump_window_ms` is a jump rather than a drift, and the quotes are pulled and held off for
    // `jump_cooldown_ms` so the sweep's momentum passes before a quote goes out again. The speed gate reads a rate over
    // seconds and this one reads a range over tens of milliseconds, which is why both exist; any of the three at zero
    // leaves the cooldown off, and that is what every recorded run asks for.
    uint64_t jump_window_ms{0};
    double jump_ticks{0.0};
    // The same jump written in basis points: when `jump_bps > 0` the trigger compares the range in bps of the current mid
    // rather than in ticks, so one setting means the same thing across instruments and mid levels (the tick ruler drifts:
    // 2.28 ticks is 12 bps at 0.19 and 9 bps at 0.25). The parser refuses a run that names both rulers.
    double jump_bps{0.0};
    // The tick-scaled jump ruler (owner decision 2026-12-21): when `jump_bps_per_tick > 0` the threshold on each view is
    // `max(kJumpFloorBps, jump_bps_per_tick * tick_bps)` bps, where `tick_bps = tick_size / mid * 1e4` -- at least K ticks
    // and never under 20 bps, so one multiplier means the same thing across instruments and mid levels while a small-tick
    // instrument cannot trigger on ordinary noise. The parser refuses a run that names it with `jump_bps` or `jump_ticks`.
    double jump_bps_per_tick{0.0};
    uint64_t jump_cooldown_ms{0};
    // The floor of the tick-scaled jump threshold in bps: the first of the two bounds `max(20, K * tick_bps)` carries.
    static constexpr double kJumpFloorBps = 20.0;

    // The effective threshold of the tick-scaled ruler for one view's mid. A non-positive tick size or mid has no
    // computable ruler and returns a negative sentinel, which neither `update_jump` nor `jump_range_active` treats as a
    // trigger (both require a positive threshold before comparing): invalid data cannot arm a jump.
    double jump_threshold_bps(double tick_size, double mid) const
    {
        // The pure ruler lives in the RiskGuardrails layer (decouple::risk::jump_threshold_bps); same arithmetic.
        return decouple::risk::jump_threshold_bps(jump_bps_per_tick, tick_size, mid);
    }

    // The directional shield: instead of pulling both sides, a downward jump (the mid falls) freezes only the bid for the
    // cooldown and an upward jump only the ask, so the other side keeps quoting and can catch the post-sweep refill. The
    // freeze is per side and per trigger: a down-sweep does not overwrite an ask freeze and vice versa.
    bool jump_directional{false};
    // The safe-side re-price on a directional freeze (default off).
    bool jump_safe_reprice{false};
    // V2 Fair Price (replay-only, default off): the cross-venue lead state and the blended fair; see
    // `strategy/lead_signal.h`. Every field defaults off; `w_ext = 0` takes the exact base path, and a freeze with
    // no tape row arriving is a no-op.
    toyquant::lead::Config lead;
    // The depth-depletion pre-warning (the v2 #4): the top-five depth drop percent over the 500 ms window, the retreat
    // distance in ticks (the affected side only) and the retreat's time-to-live. All zero disable it.
    double depth_depletion_pct{0.0};
    double depth_depletion_ticks{0.0};
    double depth_depletion_ttl_ms{0.0};
    // The ML toxicity gate (the M2 line, replay-only until the screening passes): the cal-frozen GBDT-B's p over the
    // frozen quantile retreats a side with `ml_toxicity_ticks` for `ml_toxicity_ttl_ms` -- the #4's own 2-tick/300 ms
    // action, and the union of the two latches retreats each side once. `ml_toxicity_quantile` is 1/2/5 (the cal top
    // 1%/2%/5% threshold), 0 is off.
    int ml_toxicity_quantile{0};
    double ml_toxicity_ticks{0.0};
    double ml_toxicity_ttl_ms{0.0};
    // The S0 cadence arm: bypass the 100 ms evaluation throttle (the model and the thresholds stay frozen).
    bool ml_toxicity_per_view{false};
    // The S1 inventory asymmetry: beyond this fraction of the cap the gate retreats only the exposure-increasing side,
    // the reducing side only when its score clears the top 0.5% threshold. 0 is off.
    double ml_toxicity_inventory_frac{0.0};
    // Which frozen model the gate scores with: 1 = the M2 GBDT-B, 2 = the S2 cost-weighted refit. Replay-only.
    int ml_toxicity_model{1};
    // The R1 feature export: set only by the replay's `--dump-ml-features`; called once per view with the assembly the
    // gate itself reads (the offline rows are the engine's numbers, not a re-derivation).
    std::function<void(uint64_t ts, double mid, double tick_bps, const double* bid, const double* ask, bool dd_bid,
                       bool dd_ask)>
        ml_feature_sink;
    // The v2 external flat model (replay-only): when set, the gate scores with it -- the fold chosen by the view's own
    // clock and the fold's per-instrument tau -- instead of the compile-time M2/S2 model. The scoring path of the
    // loader allocates nothing; null leaves every recorded run unchanged.
    std::shared_ptr<const toyquant::ml_toxicity::FlatModel> ml_flat_model;
    // The S3 conditional vote: the model fires only inside the depth-drop band, or below it only on the top-0.5%
    // score with the taker flow extreme. `ml_toxicity_band_lo_pct` 0 disables the S3 logic.
    double ml_toxicity_band_lo_pct{0.0};
    double ml_toxicity_band_hi_pct{0.0};
    double ml_toxicity_extreme_taker{0.0};
    // The inventory-scaled clip (the large-tick volume skew, the 2026-12-10 arm): `<|position|/cap percent>:<scale>`
    // bands. Below the first percent the adding side quotes full size; each band it crosses scales the adding side's
    // NEW quotes, while the prices and the closing side keep their size. Empty is off.
    std::vector<std::pair<double, double>> volume_skew;
    // The warmup gate: quote only after `warmup_views` valid two-sided views AND `warmup_trades` trade events. The
    // defaults (16 / 2) are the recorded rule; `warmup_max_wait_s > 0` completes the trade side after that many
    // seconds of view clock since the reset/first valid view, while still requiring the valid views (P3 DNA 0-order
    // diagnosis, 2026-12-26: on a holiday-thin tape 16 trades took 17-23 minutes, silently).
    uint64_t warmup_trades{0};
    uint64_t warmup_views{0};
    double warmup_max_wait_s{0.0};
};

// Adds a volatility halt to the L2 maker.
//
// It derives from L2MarketMakerBase instead of holding one and forwarding each callback. A wrapper has to
// hand-forward every virtual of the base, and a forgotten forward changes behaviour silently rather
// than failing to compile: InventoryAwareL2MarketMaker, which was written the other way, never
// forwarded on_queue_activity, which disabled the base's queue-hold refresh policy and its
// queue-consumption counters at the same time.
class ActiveL2MarketMaker final : public L2MarketMakerBase
{
   public:
    explicit ActiveL2MarketMaker(ActiveL2MarketMakerConfig config)
        : L2MarketMakerBase(config.base), config_(config)
    {
        // V2 Fair Price: the tape is read once, at construction, so a missing or trade-only tape fails loudly
        // instead of silently running the base arm. Both default-off paths leave `lead_` disabled.
        lead_.configure(config_.lead);
        if (config_.lead.any())
        {
            if (config_.lead.tape_path.empty())
                throw std::invalid_argument("--lead-mode requires --lead-tape=FILE");
            std::string error;
            if (!toyquant::lead::LeadTape::load(config_.lead.tape_path, config_.lead.symbol, lead_tape_, &error))
                throw std::invalid_argument("lead tape: " + error);
            if (lead_tape_.empty())
                throw std::invalid_argument("lead tape has no bookTicker rows: " + config_.lead.tape_path);
            lead_.attach(&lead_tape_);
        }
    }

    // V2 Fair Price: advance the lead tape causally to the event clock before the strategy acts.
    void on_clock(uint64_t ts) override
    {
        if (lead_.enabled()) lead_.advance_to(ts);
    }

    // V2 Fair Price: P_fair = (1 - w_ext) * P_OKX + w_ext * P_ext_lead. Off (or w_ext = 0, or no fresh external row)
    // returns the base fair unchanged, with no floating-point operation on it.
    double adjust_fair_price(const L2MarketView& view, double base_fair) const override
    {
        if (!lead_.enabled()) return base_fair;
        return lead_.blend(base_fair, view.ts);
    }

    // Test/report accessor: the lead state after the last view (counters, freeze clocks, external mid).
    const toyquant::lead::LeadState& lead_state() const { return lead_; }

    std::vector<StrategyOrder> on_top_of_book(const std::string& symbol,
                                              const TopOfBook& top) override
    {
        update_volatility(top);
        if (should_pause(0)) return pause();
        return L2MarketMakerBase::on_top_of_book(symbol, top);
    }

    std::vector<StrategyOrder> on_l2_market_view(const L2MarketView& view) override
    {
        // The #4 clocks the base's exit-size rule reads through `protective_retreat_active()` are updated below, before
        // the base builds its quotes; the hook needs this view's clock.
        gate_view_ts_ = view.ts;
        // V2 Fair Price: the pipeline's on_clock normally advanced this already; the explicit call makes a direct
        // unit test of the strategy (no pipeline) causal as well, and is idempotent.
        if (lead_.enabled()) lead_.advance_to(view.ts);
        // The STANDBY gate runs before the warmup and the halt: a disarmed seat still cancels what it holds, and a
        // warmup-reset boundary would otherwise skip the base's cancel path and leave the previous window's quotes in
        // the book (measured 2026-11-02: two 09:00:38 fills from orders that never saw a cancel).
        if (regime() == RegimeMode::Standby)
            return L2MarketMakerBase::on_l2_market_view(view);
        update_volatility(view.top, view.ts);
        update_jump(view.top, view.ts);
        // Phase C cold plugins: the caller applies the switch, so a disabled depth-depletion runs no work, allocates
        // nothing and takes no call; the 500 ms window is shared with the ML gate, which still needs it when active.
        {
            const decouple::plugins::ColdPluginSwitches cold = cold_switches();
            if (cold.depth_window_needed(cold_ml_active())) depth_plugin_.update_window(view);
            if (cold.depth_depletion) depth_plugin_.update(view, depth_params());
        }
        update_ml_toxicity(view);
        // The warmup's view side and its clock: the first valid view after a reset starts the view-clock wait; the
        // trade side completes at the trade count, or (with `warmup_max_wait_s > 0`) after that many seconds of view
        // clock, always provided both valid views have been seen.
        if (view.top.bid_price > 0.0 && view.top.ask_price > 0.0)
        {
            if (warmup_start_ts_ == 0) warmup_start_ts_ = view.ts;
            last_valid_view_ts_ = view.ts;
            ++valid_views_;
        }
        if (!warmup_complete(last_valid_view_ts_)) return {};
        if (should_pause(view.ts)) return pause();
        std::vector<StrategyOrder> orders = L2MarketMakerBase::on_l2_market_view(view);
        apply_retreats(orders, view);
        apply_inventory_clip(orders);
        const bool jump_dir = config_.jump_directional;
        const bool lead_freeze = lead_.freeze_enabled();
        if (!jump_dir && !lead_freeze) return orders;
        // The directional shield: pull the frozen side only (a cancel queued by the ledger if the order is still in
        // flight) and drop its new quotes; the other side stays in the book to catch the post-sweep refill. V2 Fair
        // Price reuses the same action for the external-lead freeze: an upward Binance move freezes the asks, a
        // downward one the bids.
        const bool bid_frozen = (jump_dir && side_frozen(Side::Buy, view.ts)) ||
                                (lead_freeze && lead_.bid_frozen(view.ts));
        const bool ask_frozen = (jump_dir && side_frozen(Side::Sell, view.ts)) ||
                                (lead_freeze && lead_.ask_frozen(view.ts));
        if (!bid_frozen && !ask_frozen) return orders;
        if (bid_frozen) request_cancel_side(Side::Buy);
        if (ask_frozen) request_cancel_side(Side::Sell);
        orders.erase(std::remove_if(orders.begin(), orders.end(),
                                    [bid_frozen, ask_frozen](const StrategyOrder& order)
                                    {
                                        return (bid_frozen && order.side == Side::Buy) ||
                                               (ask_frozen && order.side == Side::Sell);
                                    }),
                     orders.end());
        return orders;
    }

    // The ML toxicity gate (the M2 line, replay-only until the screening passes): the cal-frozen GBDT-B scored at a
    // 100 ms cadence over the M1 B feature set -- the side's 500 ms top-five drop, the drop-gated refill, the 10-level
    // OFI, the spread, L1/L5, the 1 s mid range and the taker share -- and a side whose p clears the frozen cal quantile
    // retreats with the #4's own action. The features read only the history at or before the view (ex-ante by
    // construction, the M0 contract); the model and the thresholds are in `ml_toxicity_model.h` (generated, frozen).
    // One view's ML feature row: the two sides' 17-dim vectors, the mid and the one-tick cost in bps at that mid. The
    // R1 dump and the gate read the same assembly, so the offline rows and the online decision are one computation.
    struct MlFeatures
    {
        double bid[toyquant::ml_toxicity::kFeatureCount]{};
        double ask[toyquant::ml_toxicity::kFeatureCount]{};
        double mid{0.0};
        double tick_bps{0.0};
    };

    // The per-view histories the features read: the 10-level OFI ring and the 1 s mid ring. They run whenever the gate
    // or the export is on (the export needs every view, the gate reads them at its own cadence).
    void update_ml_histories(const L2MarketView& view)
    {
        if (ml_has_prev_levels_)
        {
            MlOfiSample sample{view.ts, {}};
            for (std::size_t n = 0; n < L2MarketView::kSnapshotLevels; ++n)
            {
                const auto& pb = ml_prev_bid_levels_[n];
                const auto& nb = view.bid_levels[n];
                const auto& pa = ml_prev_ask_levels_[n];
                const auto& na = view.ask_levels[n];
                const double bid_event = (nb.price >= pb.price ? nb.size : 0.0) - (nb.price <= pb.price ? pb.size : 0.0);
                const double ask_event = (na.price <= pa.price ? na.size : 0.0) - (na.price >= pa.price ? pa.size : 0.0);
                sample.ofi[n] = bid_event - ask_event;
            }
            ml_ofi_samples_.push_back(sample);
        }
        ml_prev_bid_levels_ = view.bid_levels;
        ml_prev_ask_levels_ = view.ask_levels;
        ml_has_prev_levels_ = true;
        while (ml_ofi_samples_.size() > 1 && view.ts - ml_ofi_samples_[1].ts > 500) ml_ofi_samples_.pop_front();
        if (view.top.bid_price > 0.0 && view.top.ask_price > 0.0)
        {
            ml_mid_samples_.emplace_back(view.ts, (view.top.bid_price + view.top.ask_price) / 2.0);
            while (ml_mid_samples_.size() > 1 && view.ts - ml_mid_samples_[1].first > 1000) ml_mid_samples_.pop_front();
        }
    }

    // The M1 B set, assembled from the histories at the current view: the side's 500 ms top-five drop, the drop-gated
    // refill, the spread, L1/L5, the 1 s mid range, the 10 OFI levels summed over 500 ms, the taker share.
    void assemble_ml_features(const L2MarketView& view, MlFeatures& out) const
    {
        const auto& depth_samples = depth_plugin_.samples;
        if (depth_samples.empty()) return;
        uint64_t bid5_old = depth_samples.front().second.first;
        uint64_t ask5_old = depth_samples.front().second.second;
        uint64_t bid5_min = view.bid_top5_depth, ask5_min = view.ask_top5_depth;
        for (const auto& sample : depth_samples)
        {
            bid5_min = std::min(bid5_min, sample.second.first);
            ask5_min = std::min(ask5_min, sample.second.second);
        }
        const auto drop = [](uint64_t before, uint64_t now)
        {
            return before > 0 ? (static_cast<double>(before) - static_cast<double>(now)) / static_cast<double>(before)
                              : 0.0;
        };
        const auto refill = [](uint64_t before, uint64_t now, uint64_t low)
        {
            return before > low ? (static_cast<double>(now) - static_cast<double>(low)) /
                                      (static_cast<double>(before) - static_cast<double>(low))
                                : 0.0;
        };
        out.mid = (view.top.bid_price + view.top.ask_price) / 2.0;
        const double spread = out.mid > 0.0 ? (view.top.ask_price - view.top.bid_price) / out.mid * 1e4 : 0.0;
        out.tick_bps = out.mid > 0.0 ? config_.base.quote.tick_size / out.mid * 1e4 : 0.0;
        const double top5_total = static_cast<double>(view.bid_top5_depth) + static_cast<double>(view.ask_top5_depth);
        const double l1_l5 = top5_total > 0.0
                                 ? (static_cast<double>(view.top.bid_size) + static_cast<double>(view.top.ask_size)) /
                                       top5_total
                                 : 0.0;
        double rv = 0.0;
        if (ml_mid_samples_.size() > 1)
        {
            double low = ml_mid_samples_.front().second;
            double high = low;
            double sum = 0.0;
            for (const auto& sample : ml_mid_samples_)
            {
                low = std::min(low, sample.second);
                high = std::max(high, sample.second);
                sum += sample.second;
            }
            const double mean = sum / static_cast<double>(ml_mid_samples_.size());
            rv = mean > 0.0 ? (high - low) / mean * 1e4 : 0.0;
        }
        std::array<double, L2MarketView::kSnapshotLevels> ofi{};
        for (const auto& sample : ml_ofi_samples_)
            for (std::size_t n = 0; n < ofi.size(); ++n) ofi[n] += sample.ofi[n];
        double trade_net = 0.0;
        double trade_abs = 0.0;
        for (const auto& sample : ml_trade_samples_)
        {
            trade_net += sample.second;
            trade_abs += std::abs(sample.second);
        }
        const double taker = trade_abs > 0.0 ? trade_net / trade_abs : 0.0;
        const double bid_drop = drop(bid5_old, view.bid_top5_depth);
        const double ask_drop = drop(ask5_old, view.ask_top5_depth);
        const auto fill = [&](double* x, double side_drop, uint64_t old, uint64_t now, uint64_t low)
        {
            x[0] = side_drop;
            x[1] = refill(old, now, low);
            x[2] = old > low ? 1.0 : 0.0;
            x[3] = spread;
            x[4] = l1_l5;
            x[5] = rv;
            for (std::size_t n = 0; n < ofi.size(); ++n) x[6 + n] = ofi[n];
            x[6 + ofi.size()] = taker;
        };
        fill(out.bid, bid_drop, bid5_old, view.bid_top5_depth, bid5_min);
        fill(out.ask, ask_drop, ask5_old, view.ask_top5_depth, ask5_min);
    }

    void update_ml_toxicity(const L2MarketView& view)
    {
        if (view.ts == 0) return;
        const bool export_on = static_cast<bool>(config_.ml_feature_sink);
        if (config_.ml_toxicity_quantile <= 0 && !export_on && !config_.ml_flat_model) return;
        update_ml_histories(view);
        if (depth_plugin_.samples.empty() || view.top.bid_price <= 0.0 || view.top.ask_price <= 0.0) return;
        MlFeatures features;
        assemble_ml_features(view, features);
        // The R1 feature export: every view, in the engine's own numbers (the offline panel's rows).
        if (export_on)
            config_.ml_feature_sink(view.ts, features.mid, features.tick_bps, features.bid, features.ask,
                                    view.ts < depth_plugin_.bid_retreat_until, view.ts < depth_plugin_.ask_retreat_until);
        if (config_.ml_toxicity_quantile <= 0 && !config_.ml_flat_model) return;
        double* x_bid = features.bid;
        double* x_ask = features.ask;
        const double bid_drop = x_bid[0];
        const double ask_drop = x_ask[0];
        const double taker = x_bid[16];
        const bool flat_on = static_cast<bool>(config_.ml_flat_model);
        // The gate's evaluation cadence: the training grid's 100 ms by default (the M0 contract -- the model learned
        // the feature distribution there), or every view for the S0 cadence arm and for the v2 flat model, whose panel
        // rows are every view (the cadence the v2 contract trains on).
        if (!config_.ml_toxicity_per_view && !flat_on)
        {
            if (view.ts < ml_next_eval_ts_) return;
            ml_next_eval_ts_ = view.ts + 100;
        }
        if (flat_on)
        {
            // The v2 external model (R3's replay path): the fold is the retrain round owning the view's clock and the
            // threshold is that fold's frozen tau_i for this instrument -- so the v1 S1/S3 modifiers do not apply, and
            // the action is the #4's own retreat via the shared latch union. A timestamp outside every fold, or an
            // instrument the bundle does not carry, leaves the gate OFF rather than clamping it into a neighbouring
            // round, which would score the market with a model trained for another window.
            const int fold = config_.ml_flat_model->fold_for_ts(view.ts);
            if (ml_flat_symbol_index_ < 0)
                ml_flat_symbol_index_ = config_.ml_flat_model->symbol_index(view.symbol.str());
            if (fold < 0 || ml_flat_symbol_index_ < 0) return;
            const double p_bid_flat = config_.ml_flat_model->probability(fold, 0, x_bid);
            const double p_ask_flat = config_.ml_flat_model->probability(fold, 1, x_ask);
            const double tau_bid_flat = config_.ml_flat_model->tau(fold, ml_flat_symbol_index_, 0);
            const double tau_ask_flat = config_.ml_flat_model->tau(fold, ml_flat_symbol_index_, 1);
            if (p_bid_flat < 0.0 || p_ask_flat < 0.0 || tau_bid_flat < 0.0 || tau_ask_flat < 0.0) return;
            const uint64_t ttl = static_cast<uint64_t>(config_.ml_toxicity_ttl_ms);
            if (p_bid_flat > tau_bid_flat && view.ts >= ml_bid_retreat_until_)
            {
                ml_bid_retreat_until_ = view.ts + ttl;
                ++ml_toxicity_triggers_bid_;
            }
            if (p_ask_flat > tau_ask_flat && view.ts >= ml_ask_retreat_until_)
            {
                ml_ask_retreat_until_ = view.ts + ttl;
                ++ml_toxicity_triggers_ask_;
            }
            return;
        }
        using namespace toyquant::ml_toxicity;
        const bool s2 = config_.ml_toxicity_model == 2;
        const int q = config_.ml_toxicity_quantile;
        const double tau_bid = q == 1 ? (s2 ? bid_s2::kTauTop1 : bid::kTauTop1)
                              : q == 2 ? (s2 ? bid_s2::kTauTop2 : bid::kTauTop2)
                                       : (s2 ? bid_s2::kTauTop5 : bid::kTauTop5);
        const double tau_ask = q == 1 ? (s2 ? ask_s2::kTauTop1 : ask::kTauTop1)
                              : q == 2 ? (s2 ? ask_s2::kTauTop2 : ask::kTauTop2)
                                       : (s2 ? ask_s2::kTauTop5 : ask::kTauTop5);
        const double tau_extreme_bid = s2 ? bid_s2::kTauTop0_5 : bid::kTauTop0_5;
        const double tau_extreme_ask = s2 ? ask_s2::kTauTop0_5 : ask::kTauTop0_5;
        // The S1 inventory asymmetry: a carried position beyond the band means one side is helping to close and the
        // other is adding; the gate must not scare the closing side out of the market (it only answers the extreme
        // top-0.5% score there), while the adding side keeps the regular threshold.
        const int64_t held = net_position();
        const double cap = config_.base.risk.inventory_limit;
        const double inventory_frac = cap > 0 ? std::abs(static_cast<double>(held)) / cap : 0.0;
        const bool asymmetry = config_.ml_toxicity_inventory_frac > 0.0 &&
                               inventory_frac > config_.ml_toxicity_inventory_frac;
        const bool bid_reducing = asymmetry && held < 0;
        const bool ask_reducing = asymmetry && held > 0;
        const double p_bid = s2 ? bid_s2::probability(x_bid) : bid::probability(x_bid);
        const double p_ask = s2 ? ask_s2::probability(x_ask) : ask::probability(x_ask);
        // The S3 conditional vote (the owner's 2026-12-10 approval): with the band on the model fires only when the
        // side's 500 ms depth drop sits inside the pre-warning band (the #4's own 30% threshold is the hard trigger
        // above it), or below the band only on the top-0.5% score with the taker flow extreme in the adverse
        // direction -- the structural guard against the ordinary-day pulls.
        const bool s3 = config_.ml_toxicity_band_lo_pct > 0.0;
        const double band_lo = config_.ml_toxicity_band_lo_pct / 100.0;
        const double band_hi = config_.ml_toxicity_band_hi_pct / 100.0;
        const double flow_extreme = config_.ml_toxicity_extreme_taker;
        const bool band_bid = bid_drop >= band_lo && bid_drop < band_hi;
        const bool band_ask = ask_drop >= band_lo && ask_drop < band_hi;
        const bool quiet_bid = bid_drop < band_lo;
        const bool quiet_ask = ask_drop < band_lo;
        const bool extreme_bid = quiet_bid && p_bid > tau_extreme_bid &&
                                 (flow_extreme <= 0.0 || taker <= -flow_extreme);
        const bool extreme_ask = quiet_ask && p_ask > tau_extreme_ask &&
                                 (flow_extreme <= 0.0 || taker >= flow_extreme);
        const bool bid_armed = s3 ? ((band_bid && p_bid > tau_bid) || extreme_bid)
                                  : (bid_reducing ? p_bid > tau_extreme_bid : p_bid > tau_bid);
        const bool ask_armed = s3 ? ((band_ask && p_ask > tau_ask) || extreme_ask)
                                  : (ask_reducing ? p_ask > tau_extreme_ask : p_ask > tau_ask);
        const uint64_t ttl = static_cast<uint64_t>(config_.ml_toxicity_ttl_ms);
        if (bid_armed && view.ts >= ml_bid_retreat_until_)
        {
            ml_bid_retreat_until_ = view.ts + ttl;
            ++ml_toxicity_triggers_bid_;
        }
        if (ask_armed && view.ts >= ml_ask_retreat_until_)
        {
            ml_ask_retreat_until_ = view.ts + ttl;
            ++ml_toxicity_triggers_ask_;
        }
    }

    // The retreat itself: one side's resting orders are pulled and its new quotes go N ticks further out; the other
    // side is untouched. The #4's and the ML gate's latches are a union -- a side retreats once with the ticks of the
    // detector that armed it, never twice for a double trigger.
    void apply_retreats(std::vector<StrategyOrder>& orders, const L2MarketView& view)
    {
        if (view.ts == 0) return;
        const bool dd_on = config_.depth_depletion_ticks > 0.0;
        const bool ml_on = config_.ml_toxicity_ticks > 0.0;
        const bool bid = (dd_on && view.ts < depth_plugin_.bid_retreat_until) || (ml_on && view.ts < ml_bid_retreat_until_);
        const bool ask = (dd_on && view.ts < depth_plugin_.ask_retreat_until) || (ml_on && view.ts < ml_ask_retreat_until_);
        if (!bid && !ask) return;
        const auto ticks_of = [&](uint64_t dd_until, uint64_t ml_until)
        {
            return (dd_on && view.ts < dd_until) ? config_.depth_depletion_ticks : config_.ml_toxicity_ticks;
        };
        if (bid)
        {
            const double retreat = ticks_of(depth_plugin_.bid_retreat_until, ml_bid_retreat_until_) * config_.base.quote.tick_size;
            request_cancel_side(Side::Buy);
            for (auto& order : orders)
                if (order.side == Side::Buy && order.price - retreat > 0.0) order.price -= retreat;
        }
        if (ask)
        {
            const double retreat = ticks_of(depth_plugin_.ask_retreat_until, ml_ask_retreat_until_) * config_.base.quote.tick_size;
            request_cancel_side(Side::Sell);
            for (auto& order : orders)
                if (order.side == Side::Sell) order.price += retreat;
        }
    }

    // The inventory-scaled clip (the large-tick volume skew): the adding side's new quotes shrink with the carried
    // inventory while the price stays at the live spread. The closing side and every price are untouched; the floor is
    // the venue's minimum quantity, so a scaled quote is never refused by its own size.
    void apply_inventory_clip(std::vector<StrategyOrder>& orders)
    {
        if (config_.volume_skew.empty() || config_.base.risk.inventory_limit <= 0) return;
        const int64_t held = net_position();
        if (held == 0) return;
        const double ratio =
            std::abs(static_cast<double>(held)) / static_cast<double>(config_.base.risk.inventory_limit);
        double scale = 1.0;
        for (const auto& band : config_.volume_skew)
            if (ratio >= band.first) scale = band.second;
        if (scale >= 1.0) return;
        const uint64_t floor = std::max<uint64_t>(1, config_.base.quote.min_order_quantity);
        for (auto& order : orders)
        {
            const bool adding =
                (held > 0 && order.side == Side::Buy) || (held < 0 && order.side == Side::Sell);
            if (!adding) continue;
            const auto scaled =
                static_cast<uint64_t>(std::floor(static_cast<double>(order.quantity) * scale));
            order.quantity = std::max(floor, scaled);
        }
    }

    // Phase 5a: the subclass's view-derived state (the volatility estimate, the jump detector's samples and freezes,
    // the warmup counters) is part of the market-view state the regime boundary resets. Without the warmup counters
    // reset, the continuous process quotes at the first ACTIVE view while a fresh window run is still warming up --
    // measured 2026-12-07: the 06:00-09:00 NES window 10 fills vs the schedule segment 6, a 20 ms first-quote offset
    // that snowballed. The run's reporting counters (`risk_pause_count_`, `jump_pauses_`) are left alone.
    double flow_volatility_ticks() const override { return volatility_ticks_; }

    void reset_view_state() override
    {
        L2MarketMakerBase::reset_view_state();
        last_mid_ = 0.0;
        last_ts_ = 0;
        volatility_ticks_ = 0.0;
        jump_state_.reset_view();
        depth_plugin_.reset_view();
        market_trades_ = 0;
        valid_views_ = 0;
        warmup_start_ts_ = 0;
        last_valid_view_ts_ = 0;
    }

    void on_market_trade(const MarketTrade& trade) override
    {
        L2MarketMakerBase::on_market_trade(trade);
        ++market_trades_;
        // The ML gate's taker-share window: the aggressor-signed notional over the last 500 ms.
        if ((config_.ml_toxicity_quantile > 0 || static_cast<bool>(config_.ml_feature_sink) ||
             static_cast<bool>(config_.ml_flat_model)) &&
            trade.ts > 0 &&
            trade.quantity > 0)
        {
            const double notional = trade.price * static_cast<double>(trade.quantity) *
                                    (trade.aggressor_side == Side::Buy ? 1.0 : -1.0);
            ml_trade_samples_.emplace_back(trade.ts, notional);
            while (ml_trade_samples_.size() > 1 && trade.ts - ml_trade_samples_[1].first > 500)
                ml_trade_samples_.pop_front();
        }
    }

    StrategyMetrics metrics() const override
    {
        auto result = L2MarketMakerBase::metrics();
        result.risk_pause_count = risk_pause_count_;
        // The jump cooldown's own trigger count: `risk_pause_count` above is the aggregate of every pause that pulled
        // working quotes (speed halt plus jump cooldown), and this isolates the jump's triggers.
        result.jump_pauses = jump_state_.jump_pauses;
        result.edge_gate_skips = edge_gate_skips();
        result.min_spread_skips = min_spread_skips();
        // P0.1: the #4 retreat's per-side arming counts, so the run's own line (and the runtime state) names how often
        // the pre-warning fired and on which side.
        result.depth_depletion_triggers_bid = depth_plugin_.triggers_bid;
        result.depth_depletion_triggers_ask = depth_plugin_.triggers_ask;
        result.ml_toxicity_triggers_bid = ml_toxicity_triggers_bid_;
        result.ml_toxicity_triggers_ask = ml_toxicity_triggers_ask_;
        return result;
    }

    // The halt as of the last view, which is the state the heartbeat reports. The cooldown compares against the
    // view clock, so the answer is "paused at the last decision the strategy made"; a feed that has gone silent
    // is a different fact, and the heartbeat's quote age is what says that one.
    QuoteState quote_state() const override
    {
        QuoteState state = L2MarketMakerBase::quote_state();
        state.risk_paused = should_pause(last_ts_);
        // The warmup progress at this beat: the heartbeat and the runtime state JSON read it, so a warming seat says
        // `state=warmup ... warmup_trades=x/16 warmup_views=y/2` rather than `quoting, orders_sent=0`. The elapsed
        // time is on the view clock of the last valid view, not the wall clock: a feed that has gone silent is the
        // heartbeat's quote-age fact, not a warmup that ended by itself.
        state.strategy_warming = !warmup_complete(last_valid_view_ts_);
        state.warmup_trades_seen = market_trades_;
        state.warmup_trades_needed = config_.warmup_trades;
        state.warmup_views_seen = valid_views_;
        state.warmup_views_needed = config_.warmup_views;
        return state;
    }

    double volatility_ticks() const
    {
        return volatility_ticks_;
    }

    // Whether the mid's range over the last `jump_window_ms` is wide enough to be called a jump. This is the state the
    // amend's toxicity switch reads; the pause below is the same detector plus a cooldown. Public because it is the only
    // observable of the window's unit, and a test that cannot see it cannot pin the millisecond arithmetic.
    // Phase C: the cold-mechanism switches (derived from the flat profile keys) and the plugin parameter blocks.
    decouple::plugins::ColdPluginSwitches cold_switches() const
    {
        decouple::plugins::ColdPluginSwitches s;
        s.depth_depletion = config_.depth_depletion_pct > 0.0 && config_.depth_depletion_ticks > 0.0 &&
                            config_.depth_depletion_ttl_ms > 0.0;
        s.markout_cover = config_.base.quote.markout_cover;
        s.own_share_cap = config_.base.policy.own_share_cap > 0.0;
        s.dyn_budget = config_.base.policy.dyn_budget;
        s.edge_cover = config_.base.quote.edge_cover_ticks > 0.0;
        s.wind_down = config_.base.risk.wind_down_skew_minutes > 0 && config_.base.risk.wind_down_end_minute > 0.0;
        s.max_hold = config_.base.risk.max_hold_seconds > 0.0;
        return s;
    }

    bool cold_ml_active() const
    {
        return config_.ml_toxicity_quantile > 0 || static_cast<bool>(config_.ml_feature_sink) ||
               static_cast<bool>(config_.ml_flat_model);
    }

    decouple::plugins::DepthDepletionParams depth_params() const
    {
        return {config_.depth_depletion_pct, config_.depth_depletion_ticks, config_.depth_depletion_ttl_ms};
    }

    // The jump/pause state machine lives in the RiskGuardrails layer (decouple::risk::JumpPauseState); these are the
    // one-line adapters the strategy keeps so the call sites and hooks stay where they were.
    decouple::risk::JumpPauseParams jump_pause_params() const
    {
        return {config_.jump_ticks, config_.jump_bps, config_.jump_bps_per_tick, config_.base.quote.tick_size,
                config_.jump_window_ms, config_.jump_cooldown_ms, config_.jump_directional, config_.jump_safe_reprice};
    }

    bool jump_range_active() const
    {
        // The same threshold update() compares against, recomputed from the window's ending mid so the state and the
        // pause trigger agree on one view's ruler.
        return jump_state_.range_active(jump_pause_params());
    }

    // The base's exit-size rule asks the #4 pair through this hook (public override of the base's protected one): a
    // jump freeze or a depth-depletion retreat on either side is a fast one-sided tape, so the exit size stays full.
    // The base's drift-state hook (public override): a jump trigger on either side within the frozen 30 s window.
    bool drift_state_active() const override
    {
        if (jump_state_.last_jump_ts == 0 || gate_view_ts_ < jump_state_.last_jump_ts) return false;
        const uint64_t units = clock_units_per_second(gate_view_ts_);
        if (units == 0) return false;
        return gate_view_ts_ - jump_state_.last_jump_ts < 30ULL * units;
    }

    bool protective_retreat_active() const override
    {
        const uint64_t ts = gate_view_ts_;
        return ts < depth_plugin_.bid_retreat_until || ts < depth_plugin_.ask_retreat_until ||
               ts < jump_state_.bid_cooldown_until || ts < jump_state_.ask_cooldown_until;
    }

    // The directional shield's state per side: a freeze armed by a downward jump covers only the bid, and the ask keeps
    // quoting (and vice versa). Both can be armed at once in a violent two-way tape, which is why there are two clocks.
    bool side_frozen(Side side, uint64_t ts) const
    {
        return jump_state_.side_frozen(config_.jump_directional, side == Side::Buy, ts);
    }

   private:
    // Which ruler the halt reads. A tick speed is a price speed once the instrument is known, and which ruler is right is
    // a property of the instrument rather than of the rule (see the field's note). Exactly one of the two branches is live:
    // the parser accepts one flag and the other threshold stays at its default of 0.  The pure predicate is in
    // RiskGuardrails (decouple::risk::halted_by_speed).
    bool halted_by_speed() const
    {
        return decouple::risk::halted_by_speed(config_.pause_after_bps_per_second, config_.pause_after_ticks_per_second,
                                               volatility_ticks_, config_.base.quote.tick_size, last_mid_);
    }

    bool should_pause(uint64_t ts) const
    {
        if (halted_by_speed()) return true;
        // The cooldown is a property of the clock: a quote that goes out during the sweep is the fill this rule
        // exists to refuse, so the pause holds until the window it was armed for has passed.
        return jump_state_.paused(ts);
    }


    // The jump detector: how far the mid has travelled inside the last `jump_window_ms`, compared against
    // `jump_ticks`. A range rather than a rate, because a speed over this feed's gaps measures the gaps (see the note
    // on `pause_after_ticks_per_second`), and a range over a fixed window is the measurement the rule asks for.
    //
    // The window is milliseconds of *book* time, so it is turned into the view clock's own unit through
    // `clock_units_per_second`: the view clock is milliseconds on an OKX cut (`1794834900007`) and microseconds on the
    // Deribit fixtures, and a raw `* 1000` made a 40 ms window forty seconds on every OKX cut. Found 2026-11-26 while
    // wiring the toxicity switch, which needs this number to mean what its flag says; the row that read "the cooldown
    // kills the flow (0-1 fills)" was measured through that defect and is re-measured rather than quoted.
    void update_jump(const TopOfBook& top, uint64_t ts)
    {
        if (config_.jump_window_ms == 0 ||
            (config_.jump_ticks <= 0.0 && config_.jump_bps <= 0.0 && config_.jump_bps_per_tick <= 0.0) || ts == 0)
            return;
        if (top.bid_price <= 0.0 || top.ask_price <= 0.0 || config_.base.quote.tick_size <= 0.0) return;
        const uint64_t units = clock_units_per_second(ts);
        if (units == 0) return;
        bool request_refresh = false;
        jump_state_.update(jump_pause_params(), top.bid_price, top.ask_price, ts, units, request_refresh);
        // The safe-side re-price: only on the view that arms the side; request_full_refresh() only sets the base's
        // next-quote-build flag, so doing it after the state update is the same decision the old in-update call made.
        if (request_refresh) request_full_refresh();
    }

   protected:
    // The switch's whole state, and the reason it lives on this class: the range is here and the flow is in the base, so
    // one flag reads both triggers and neither has to know about the other's window.
    bool toxicity_state() const override
    {
        return jump_range_active() || L2MarketMakerBase::toxicity_state();
    }

   private:

    // The warmup's completion at `ts` (the view clock of the view being decided, or the last valid view for a
    // heartbeat between views). Both valid views are always required; the trade side is the trade count, or -- when
    // `warmup_max_wait_s > 0` -- that many seconds of view clock since the reset/first valid view. With the default
    // 16 trades / 2 views / no time bound this is the recorded rule, bit for bit.
    bool warmup_complete(uint64_t ts) const
    {
        if (valid_views_ < config_.warmup_views) return false;
        if (market_trades_ >= config_.warmup_trades) return true;
        if (config_.warmup_max_wait_s <= 0.0 || warmup_start_ts_ == 0 || ts <= warmup_start_ts_) return false;
        const double units = static_cast<double>(clock_units_per_second(ts));
        if (!(units > 0.0)) return false;
        return static_cast<double>(ts - warmup_start_ts_) / units >= config_.warmup_max_wait_s;
    }

    std::vector<StrategyOrder> pause()
    {
        if (working_order_count() > 0) ++risk_pause_count_;
        request_cancel_all();
        return {};
    }

    void update_volatility(const TopOfBook& top, uint64_t ts = 0)
    {
        if (top.bid_price <= 0.0 || top.ask_price <= 0.0 || config_.base.quote.tick_size <= 0.0)
            return;

        const double mid = (top.bid_price + top.ask_price) / 2.0;
        if (last_mid_ > 0.0)
        {
            const double move_ticks = std::abs(mid - last_mid_) / config_.base.quote.tick_size;
            double normalized_move_ticks = move_ticks;
            if (ts > 0 && last_ts_ > 0 && ts > last_ts_)
            {
                // The divisor is the clock's own, not a constant. On an OKX cut (milliseconds) the old `/1e6` made a
                // one-tick move over 100 ms read as ten thousand ticks a second, and the floor below caps that at a
                // factor of five rather than a thousand -- which is why the halt still fired and every threshold from
                // 1.0 to 50.0 landed in the same place (`docs/L2_FLAGS.md`). Measured 2026-11-29.
                const double elapsed_seconds = static_cast<double>(ts - last_ts_) /
                                               static_cast<double>(clock_units_per_second(ts));
                normalized_move_ticks =
                    move_ticks /
                    std::max(elapsed_seconds, std::max(config_.min_elapsed_seconds, 0.0));
            }
            volatility_ticks_ = config_.volatility_alpha * normalized_move_ticks +
                                (1.0 - config_.volatility_alpha) * volatility_ticks_;
        }
        last_mid_ = mid;
        last_ts_ = ts;
    }

    ActiveL2MarketMakerConfig config_;
    double last_mid_{0.0};
    uint64_t last_ts_{0};
    double volatility_ticks_{0.0};
    uint64_t risk_pause_count_{0};
    // The jump/pause state machine (samples, window range/mid, directional freezes, cooldown, trigger count) is the
    // RiskGuardrails layer's JumpPauseState; the strategy keeps only the adapters above.
    decouple::risk::JumpPauseState jump_state_;
    // The depth-depletion plugin (Phase C): the 500 ms top-five window, per-side retreat clocks and arming counters
    // live in decouple::plugins::DepthDepletionPlugin; the strategy asks cold_switches() before running it.
    decouple::plugins::DepthDepletionPlugin depth_plugin_;
    uint64_t gate_view_ts_{0};
    // The ML toxicity gate's state: the 500 ms OFI ring (per update), the 500 ms trade ring, the 1 s mid ring, the
    // previous view's level snapshots, the 100 ms evaluation clock and the per-side retreat latches and counters.
    struct MlOfiSample
    {
        uint64_t ts{0};
        std::array<double, L2MarketView::kSnapshotLevels> ofi{};
    };
    std::deque<MlOfiSample> ml_ofi_samples_;
    std::deque<std::pair<uint64_t, double>> ml_trade_samples_;
    std::deque<std::pair<uint64_t, double>> ml_mid_samples_;
    std::array<DepthLevelSnapshot, L2MarketView::kSnapshotLevels> ml_prev_bid_levels_{};
    std::array<DepthLevelSnapshot, L2MarketView::kSnapshotLevels> ml_prev_ask_levels_{};
    bool ml_has_prev_levels_{false};
    uint64_t ml_next_eval_ts_{0};
    // The v2 flat bundle's symbol row, resolved from the first view's symbol; -1 until then (and -1 forever when the
    // bundle carries no row for this instrument, which makes the gate refuse rather than score the wrong tau).
    int ml_flat_symbol_index_{-1};
    uint64_t ml_bid_retreat_until_{0};
    uint64_t ml_ask_retreat_until_{0};
    uint64_t ml_toxicity_triggers_bid_{0};
    uint64_t ml_toxicity_triggers_ask_{0};
    uint64_t market_trades_{0};
    uint64_t valid_views_{0};
    // The warmup's view clock: the first valid view after a reset starts `warmup_start_ts_`; `last_valid_view_ts_`
    // is what `quote_state()` evaluates the time bound at between views.
    uint64_t warmup_start_ts_{0};
    uint64_t last_valid_view_ts_{0};
    // V2 Fair Price: the signal state and the tape it reads (replay-only; both inert when the mode is off).
    toyquant::lead::LeadState lead_;
    toyquant::lead::LeadTape lead_tape_;
};
