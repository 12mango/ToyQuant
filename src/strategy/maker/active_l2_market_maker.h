#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

#include "strategy/maker/l2_market_maker_base.h"
#include "strategy/maker/ml_toxicity_flat_model.h"
#include "strategy/maker/ml_toxicity_model.h"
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
        if (!(jump_bps_per_tick > 0.0) || !(tick_size > 0.0) || !(mid > 0.0)) return -1.0;
        return std::max(kJumpFloorBps, jump_bps_per_tick * tick_size / mid * 1.0e4);
    }

    // The directional shield: instead of pulling both sides, a downward jump (the mid falls) freezes only the bid for the
    // cooldown and an upward jump only the ask, so the other side keeps quoting and can catch the post-sweep refill. The
    // freeze is per side and per trigger: a down-sweep does not overwrite an ask freeze and vice versa.
    bool jump_directional{false};
    // The safe-side re-price on a directional freeze (default off).
    bool jump_safe_reprice{false};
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
    uint64_t warmup_trades{0};
    uint64_t warmup_views{0};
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
    }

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
        // The STANDBY gate runs before the warmup and the halt: a disarmed seat still cancels what it holds, and a
        // warmup-reset boundary would otherwise skip the base's cancel path and leave the previous window's quotes in
        // the book (measured 2026-11-02: two 09:00:38 fills from orders that never saw a cancel).
        if (regime() == RegimeMode::Standby)
            return L2MarketMakerBase::on_l2_market_view(view);
        update_volatility(view.top, view.ts);
        update_jump(view.top, view.ts);
        update_depth_window(view);
        update_depth_depletion(view);
        update_ml_toxicity(view);
        if (view.top.bid_price > 0.0 && view.top.ask_price > 0.0) ++valid_views_;
        if (!warmup_complete()) return {};
        if (should_pause(view.ts)) return pause();
        std::vector<StrategyOrder> orders = L2MarketMakerBase::on_l2_market_view(view);
        apply_retreats(orders, view);
        apply_inventory_clip(orders);
        if (!config_.jump_directional) return orders;
        // The directional shield: pull the frozen side only (a cancel queued by the ledger if the order is still in
        // flight) and drop its new quotes; the other side stays in the book to catch the post-sweep refill.
        const bool bid_frozen = side_frozen(Side::Buy, view.ts);
        const bool ask_frozen = side_frozen(Side::Sell, view.ts);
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

    // The v2 #4 detector: the top-five depth drop over the 500 ms window, one side at a time. The retreat is the
    // affected side only (a bid collapse retreats the bid; the ask is untouched -- the P1 two-sided lesson stands). The
    // latch is the retreat's own until-bound; a side re-arms only after its drop has recovered below half the threshold,
    // so a depth flickering at the threshold cannot turn into a cancel/place storm against the venue's rate limits.
    // The 500 ms top-five window the #4 trigger and the ML gate both read. The sample keeping lives here rather than
    // in the #4's method because the model-only arm turns the #4's flags off and still needs the window.
    void update_depth_window(const L2MarketView& view)
    {
        const bool depth_depletion_on = config_.depth_depletion_pct > 0.0 && config_.depth_depletion_ticks > 0.0 &&
                                        config_.depth_depletion_ttl_ms > 0.0;
        const bool ml_active = config_.ml_toxicity_quantile > 0 || static_cast<bool>(config_.ml_feature_sink) ||
                               static_cast<bool>(config_.ml_flat_model);
        if ((!depth_depletion_on && !ml_active) || view.ts == 0) return;
        depth_samples_.emplace_back(view.ts, std::make_pair(view.bid_top5_depth, view.ask_top5_depth));
        // Keep the last sample at or before the window's start: the drop is measured against it (the study's
        // t - 500 ms ruler), so the trim must not drop it before the comparison.
        while (depth_samples_.size() > 1 && view.ts - depth_samples_[1].first > 500)
            depth_samples_.pop_front();
    }

    void update_depth_depletion(const L2MarketView& view)
    {
        if (config_.depth_depletion_pct <= 0.0 || config_.depth_depletion_ticks <= 0.0 ||
            config_.depth_depletion_ttl_ms == 0.0 || view.ts == 0 || depth_samples_.empty())
            return;
        const auto& baseline = depth_samples_.front();
        if (baseline.first >= view.ts) return;
        const double threshold = config_.depth_depletion_pct / 100.0;
        const auto drop = [](uint64_t before, uint64_t now)
        {
            return before > 0 ? (static_cast<double>(before) - static_cast<double>(now)) / static_cast<double>(before)
                              : 0.0;
        };
        const double bid_drop = drop(baseline.second.first, view.bid_top5_depth);
        const double ask_drop = drop(baseline.second.second, view.ask_top5_depth);
        if (bid_drop < threshold * 0.5) bid_depletion_recovered_ = true;
        if (view.ts >= bid_retreat_until_ && bid_drop >= threshold && bid_depletion_recovered_)
        {
            bid_retreat_until_ = view.ts + static_cast<uint64_t>(config_.depth_depletion_ttl_ms);
            bid_depletion_recovered_ = false;
            // The v2 plan's counter (P0.1): every arming is one observation, so the live canary can compare the
            // retreat's rate with the replay's instead of guessing it from the order stream.
            ++depth_depletion_triggers_bid_;
        }
        if (ask_drop < threshold * 0.5) ask_depletion_recovered_ = true;
        if (view.ts >= ask_retreat_until_ && ask_drop >= threshold && ask_depletion_recovered_)
        {
            ask_retreat_until_ = view.ts + static_cast<uint64_t>(config_.depth_depletion_ttl_ms);
            ask_depletion_recovered_ = false;
            ++depth_depletion_triggers_ask_;
        }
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
        if (depth_samples_.empty()) return;
        uint64_t bid5_old = depth_samples_.front().second.first;
        uint64_t ask5_old = depth_samples_.front().second.second;
        uint64_t bid5_min = view.bid_top5_depth, ask5_min = view.ask_top5_depth;
        for (const auto& sample : depth_samples_)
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
        if (depth_samples_.empty() || view.top.bid_price <= 0.0 || view.top.ask_price <= 0.0) return;
        MlFeatures features;
        assemble_ml_features(view, features);
        // The R1 feature export: every view, in the engine's own numbers (the offline panel's rows).
        if (export_on)
            config_.ml_feature_sink(view.ts, features.mid, features.tick_bps, features.bid, features.ask,
                                    view.ts < bid_retreat_until_, view.ts < ask_retreat_until_);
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
        const bool bid = (dd_on && view.ts < bid_retreat_until_) || (ml_on && view.ts < ml_bid_retreat_until_);
        const bool ask = (dd_on && view.ts < ask_retreat_until_) || (ml_on && view.ts < ml_ask_retreat_until_);
        if (!bid && !ask) return;
        const auto ticks_of = [&](uint64_t dd_until, uint64_t ml_until)
        {
            return (dd_on && view.ts < dd_until) ? config_.depth_depletion_ticks : config_.ml_toxicity_ticks;
        };
        if (bid)
        {
            const double retreat = ticks_of(bid_retreat_until_, ml_bid_retreat_until_) * config_.base.quote.tick_size;
            request_cancel_side(Side::Buy);
            for (auto& order : orders)
                if (order.side == Side::Buy && order.price - retreat > 0.0) order.price -= retreat;
        }
        if (ask)
        {
            const double retreat = ticks_of(ask_retreat_until_, ml_ask_retreat_until_) * config_.base.quote.tick_size;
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
        jump_samples_.clear();
        depth_samples_.clear();
        bid_retreat_until_ = 0;
        ask_retreat_until_ = 0;
        bid_depletion_recovered_ = true;
        ask_depletion_recovered_ = true;
        bid_cooldown_until_ = 0;
        ask_cooldown_until_ = 0;
        jump_cooldown_until_ = 0;
        jump_range_ticks_ = 0.0;
        jump_range_bps_ = 0.0;
        market_trades_ = 0;
        valid_views_ = 0;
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
        result.jump_pauses = jump_pauses_;
        result.edge_gate_skips = edge_gate_skips();
        result.min_spread_skips = min_spread_skips();
        // P0.1: the #4 retreat's per-side arming counts, so the run's own line (and the runtime state) names how often
        // the pre-warning fired and on which side.
        result.depth_depletion_triggers_bid = depth_depletion_triggers_bid_;
        result.depth_depletion_triggers_ask = depth_depletion_triggers_ask_;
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
        return state;
    }

    double volatility_ticks() const
    {
        return volatility_ticks_;
    }

    // Whether the mid's range over the last `jump_window_ms` is wide enough to be called a jump. This is the state the
    // amend's toxicity switch reads; the pause below is the same detector plus a cooldown. Public because it is the only
    // observable of the window's unit, and a test that cannot see it cannot pin the millisecond arithmetic.
    bool jump_range_active() const
    {
        if (config_.jump_bps_per_tick > 0.0)
        {
            // The same threshold `update_jump` compares against, recomputed from the window's ending mid so the state
            // and the pause trigger agree on one view's ruler.
            const double threshold = config_.jump_threshold_bps(config_.base.quote.tick_size, jump_mid_);
            return threshold > 0.0 && jump_range_bps_ >= threshold;
        }
        if (config_.jump_bps > 0.0) return jump_range_bps_ >= config_.jump_bps;
        return config_.jump_ticks > 0.0 && jump_range_ticks_ >= config_.jump_ticks;
    }

    // The base's exit-size rule asks the #4 pair through this hook (public override of the base's protected one): a
    // jump freeze or a depth-depletion retreat on either side is a fast one-sided tape, so the exit size stays full.
    // The base's drift-state hook (public override): a jump trigger on either side within the frozen 30 s window.
    bool drift_state_active() const override
    {
        if (last_jump_ts_ == 0 || gate_view_ts_ < last_jump_ts_) return false;
        const uint64_t units = clock_units_per_second(gate_view_ts_);
        if (units == 0) return false;
        return gate_view_ts_ - last_jump_ts_ < 30ULL * units;
    }

    bool protective_retreat_active() const override
    {
        const uint64_t ts = gate_view_ts_;
        return ts < bid_retreat_until_ || ts < ask_retreat_until_ ||
               ts < bid_cooldown_until_ || ts < ask_cooldown_until_;
    }

    // The directional shield's state per side: a freeze armed by a downward jump covers only the bid, and the ask keeps
    // quoting (and vice versa). Both can be armed at once in a violent two-way tape, which is why there are two clocks.
    bool side_frozen(Side side, uint64_t ts) const
    {
        if (!config_.jump_directional || ts == 0) return false;
        return side == Side::Buy ? ts < bid_cooldown_until_ : ts < ask_cooldown_until_;
    }

   private:
    // Which ruler the halt reads. A tick speed is a price speed once the instrument is known, and which ruler is right is
    // a property of the instrument rather than of the rule (see the field's note). Exactly one of the two branches is live:
    // the parser accepts one flag and the other threshold stays at its default of 0.
    bool halted_by_speed() const
    {
        if (config_.pause_after_bps_per_second > 0.0 && last_mid_ > 0.0 && config_.base.quote.tick_size > 0.0)
        {
            const double speed_bps = volatility_ticks_ * config_.base.quote.tick_size / last_mid_ * 1.0e4;
            return speed_bps >= config_.pause_after_bps_per_second;
        }
        return volatility_ticks_ >= config_.pause_after_ticks_per_second;
    }

    bool should_pause(uint64_t ts) const
    {
        if (halted_by_speed()) return true;
        // The cooldown is a property of the clock: a quote that goes out during the sweep is the fill this rule
        // exists to refuse, so the pause holds until the window it was armed for has passed.
        return ts > 0 && ts < jump_cooldown_until_;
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
        jump_samples_.emplace_back(ts, (top.bid_price + top.ask_price) / 2.0);
        const uint64_t window = config_.jump_window_ms * units / 1'000ULL;
        while (!jump_samples_.empty() && ts - jump_samples_.front().first > window)
            jump_samples_.pop_front();
        // A bound on memory rather than on the rule: a window of tens of milliseconds holds a few samples, and this
        // only matters for a feed whose timestamps collapse.
        while (jump_samples_.size() > 256) jump_samples_.pop_front();
        double low = jump_samples_.front().second;
        double high = low;
        for (const auto& sample : jump_samples_)
        {
            low = std::min(low, sample.second);
            high = std::max(high, sample.second);
        }
        jump_range_ticks_ = (high - low) / config_.base.quote.tick_size;
        const double mid_now = (top.bid_price + top.ask_price) / 2.0;
        jump_mid_ = mid_now;
        jump_range_bps_ = mid_now > 0.0 ? (high - low) / mid_now * 1.0e4 : 0.0;
        bool triggered = false;
        if (config_.jump_bps_per_tick > 0.0)
        {
            const double threshold = config_.jump_threshold_bps(config_.base.quote.tick_size, mid_now);
            triggered = threshold > 0.0 && jump_range_bps_ >= threshold;
        }
        else if (config_.jump_bps > 0.0)
            triggered = jump_range_bps_ >= config_.jump_bps;
        else
            triggered = jump_range_ticks_ >= config_.jump_ticks;
        if (!triggered) return;
        // The state machine's drift clock: a trigger on either side opens the frozen 30 s window the base's
        // state-routed exit reads; it is recorded before the cooldown branches so a zero-cooldown detector still arms it.
        last_jump_ts_ = ts;
        // Without a cooldown the detector is a state rather than a pull: the toxicity switch reads the range and keeps
        // the quotes up, and the pause is what a cooldown asks for.
        if (config_.jump_cooldown_ms == 0) return;
        const uint64_t until = ts + config_.jump_cooldown_ms * units / 1'000ULL;
        if (config_.jump_directional)
        {
            // The direction is the window's net move: the mid below where the window opened is a downward sweep (the
            // bid was hit), above is an upward one. Each side has its own freeze clock, so a down-then-up tape arms the
            // bid and then the ask instead of one overwriting the other.
            const bool downward = mid_now < jump_samples_.front().second;
            // The safe-side re-price: only on the view that arms the side (a freeze that was already standing does not
            // re-price again), force the base's next quote build to replace both resting sides, so the un-hit side
            // leaves its pre-jump price for the current fair instead of the queue-hold stale quote.
            if (config_.jump_safe_reprice &&
                !side_frozen(downward ? Side::Buy : Side::Sell, ts))
            {
                request_full_refresh();
            }
            if (downward)
                bid_cooldown_until_ = std::max(bid_cooldown_until_, until);
            else
                ask_cooldown_until_ = std::max(ask_cooldown_until_, until);
            ++jump_pauses_;
            return;
        }
        if (until > jump_cooldown_until_)
        {
            jump_cooldown_until_ = until;
            ++jump_pauses_;
        }
    }

   protected:
    // The switch's whole state, and the reason it lives on this class: the range is here and the flow is in the base, so
    // one flag reads both triggers and neither has to know about the other's window.
    bool toxicity_state() const override
    {
        return jump_range_active() || L2MarketMakerBase::toxicity_state();
    }

   private:

    bool warmup_complete() const
    {
        return market_trades_ >= config_.warmup_trades && valid_views_ >= config_.warmup_views;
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
    // The cooldown's own state: the samples inside the window, when it ends, and how often it was armed.
    std::deque<std::pair<uint64_t, double>> jump_samples_;
    // The directional freezes: one clock per side, armed by the jump in that direction (the shield's whole state).
    // The depth-depletion state: a 500 ms window of the top-five sums and the per-side retreat clocks. The latch is the
    // retreat's own until-bound; a side re-arms only after its drop has recovered below half the threshold (the
    // debounce), so a depth flickering at the threshold cannot turn into a cancel/place storm.
    std::deque<std::pair<uint64_t, std::pair<uint64_t, uint64_t>>> depth_samples_;
    uint64_t bid_retreat_until_{0};
    uint64_t ask_retreat_until_{0};
    bool bid_depletion_recovered_{true};
    bool ask_depletion_recovered_{true};
    uint64_t gate_view_ts_{0};
    uint64_t last_jump_ts_{0};
    uint64_t bid_cooldown_until_{0};
    uint64_t ask_cooldown_until_{0};
    uint64_t jump_cooldown_until_{0};
    uint64_t jump_pauses_{0};
    // The #4 retreat's reporting counters (P0.1): the per-side arming counts, read by [STRATEGY_METRICS] and the
    // runtime state. They are reporting counters, like `jump_pauses_`, and the view-state reset leaves them alone.
    uint64_t depth_depletion_triggers_bid_{0};
    uint64_t depth_depletion_triggers_ask_{0};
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
    // The range the last window held, in ticks: the state the toxicity switch reads, kept even when no cooldown is set.
    double jump_range_ticks_{0.0};
    // The same range in bps of the current mid, the ruler `jump_bps` and the tick-scaled ruler read.
    double jump_range_bps_{0.0};
    // The mid the last valid window ended at: the tick-scaled ruler recomputes its threshold against this mid so
    // `jump_range_active` and the pause trigger compare on the same view's ruler.
    double jump_mid_{0.0};
    uint64_t market_trades_{0};
    uint64_t valid_views_{0};
};
