#include "app/application.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <immintrin.h>
#include <iterator>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include "lines/carry_ledger.h"
#include "accounting/portfolio.h"
#include "lines/live_venue.h"
#include "lines/tcp_venue_transport.h"
#include "lines/reconciliation.h"
#include "app/multi_book.h"
#include "app/pipeline.h"
#include "app/heartbeat.h"
#include "app/session_state.h"
#include "app/strategy_factory.h"
#include "app/halt_lock.h"
#include "app/live_identity.h"
#include "strategy/maker/ml_toxicity_model.h"
#include "strategy/maker/ml_toxicity_flat_model.h"
#include "app/close_out_controller.h"
#include "app/l2_session.h"
#include "app/reload_signal.h"
#include "app/live_venue_driver.h"
#include "app/replay_driver.h"
#include "app/tick_recorder.h"
#include "calib/calib_oracle.h"
#include "common/instrument_spec.h"
#include "lines/venue_auth.h"
#include "common/termination.h"
#include "exchange/matching_engine.h"
#include "lines/order_gateway.h"
#include "lines/paper_broker.h"
#include "lines/recorded_venue.h"
#include "lines/session_shutdown.h"
#include "common/tick.h"
#include "lines/legacy/tick_pipeline.h"
#include "lines/legacy/csv_feed.h"
#include "market/funding_rate.h"
#include "market/l2_replay_feed.h"
#include "market/market_event_recorder.h"
#include "market/merged_event_reader.h"
#include "market/threaded_l2_replay.h"
#include "market/replay_feed.h"
#include "lines/legacy/udp_feed.h"
#include "market/ws_feed.h"
#include "lines/legacy/order_book.h"
#include "orderbook/l2_orderbook.h"
#include "utils/logger.h"

namespace
{
// The R1 feature export (replay-only): one CSV per session, one row per view of the engine's own feature assembly.
std::function<void(uint64_t, double, double, const double*, const double*, bool, bool)> ml_feature_sink_for(
    const std::string& prefix, int every)
{
    if (prefix.empty()) return {};
    const int stride = every > 0 ? every : 1;
    auto file = std::make_shared<std::ofstream>(prefix + ".csv", std::ios::trunc);
    if (!*file) return {};
    *file << "ts,mid,tick_bps";
    for (int i = 1; i <= toyquant::ml_toxicity::kFeatureCount; ++i) *file << ",bid_" << i;
    for (int i = 1; i <= toyquant::ml_toxicity::kFeatureCount; ++i) *file << ",ask_" << i;
    *file << ",dd_bid,dd_ask\n";
    auto counter = std::make_shared<uint64_t>(0);
    return [file, counter, stride](uint64_t ts, double mid, double tick_bps, const double* bid, const double* ask,
                                   bool dd_bid, bool dd_ask)
    {
        if ((*counter)++ % static_cast<uint64_t>(stride) != 0) return;
        std::ostream& out = *file;
        out.precision(10);
        out << ts << ',' << mid << ',' << tick_bps;
        for (int i = 0; i < toyquant::ml_toxicity::kFeatureCount; ++i) out << ',' << bid[i];
        for (int i = 0; i < toyquant::ml_toxicity::kFeatureCount; ++i) out << ',' << ask[i];
        out << ',' << (dd_bid ? 1 : 0) << ',' << (dd_ask ? 1 : 0) << '\n';
    };
}


// The schedule name app_config accepted, as the strategy's own enum. app_config is the one that validates the
// three names, so an unrecognised string cannot reach here.
ExecutionAlgo execution_algo_of(const std::string& name)
{
    if (name == "twap") return ExecutionAlgo::Twap;
    if (name == "pov") return ExecutionAlgo::Pov;
    return ExecutionAlgo::Market;
}

// The crossed-book count as a suffix for the `[L2 DATA]` line, empty when the count is zero so every recorded line
// that had no crossed snapshot keeps the bytes it had. It rides on that line because the line already says how much
// depth arrived, and a count of the depth that arrived unusable belongs beside it.
std::string crossed_book_suffix(uint64_t crossed)
{
    if (crossed == 0) return {};
    return " crossed_book_batches=" + std::to_string(crossed);
}

// The wall clock in epoch milliseconds: the adopted start's own moment for the HALTED lock's UTC day, the ledger's
// entry timestamp and the strategy's aging/hold seed. The market feed's events carry the same order of magnitude.
int64_t wall_clock_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// The adopted start's exclusive lock on <state>/locks/<seat>.start, held for the process's life: a manual start racing
// the unit, or a retry before the previous process released the lock, refuses immediately instead of interleaving two
// cancel/adopt sequences. Flat starts do not take it (their path stays bit-identical); the lock is an `flock` on a
// file, so a crashed process releases it automatically and the next start succeeds without a stale file to clean.
class StartFlock
{
  public:
    StartFlock() = default;
    ~StartFlock() { release(); }
    StartFlock(const StartFlock&) = delete;
    StartFlock& operator=(const StartFlock&) = delete;

    bool acquire(const std::string& path, std::string& error)
    {
        release();
        std::error_code code;
        std::filesystem::create_directories(std::filesystem::path(path).parent_path(), code);
        if (code)
        {
            error = "cannot create " + std::filesystem::path(path).parent_path().string() + ": " + code.message();
            return false;
        }
        fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (fd_ < 0)
        {
            error = "cannot open " + path + ": " + std::strerror(errno);
            return false;
        }
        if (::flock(fd_, LOCK_EX | LOCK_NB) != 0)
        {
            const int saved = errno;
            ::close(fd_);
            fd_ = -1;
            error = "another start holds " + path + " (a manual start or the unit is already running): " +
                    std::strerror(saved);
            return false;
        }
        path_ = path;
        return true;
    }

    void release()
    {
        if (fd_ >= 0)
        {
            ::flock(fd_, LOCK_UN);
            ::close(fd_);
            fd_ = -1;
        }
    }

  private:
    int fd_{-1};
    std::string path_;
};

std::string crossed_book_suffix(const L2OrderBook& book)
{
    return crossed_book_suffix(book.crossed_batches());
}

std::string crossed_book_suffix(const MultiBook& books)
{
    uint64_t crossed = 0;
    for (const auto& leg : books.legs())
        if (leg->book != nullptr) crossed += leg->book->crossed_batches();
    return crossed_book_suffix(crossed);
}

// The same shape for the prints: how many arrived without a current midpoint, and how many of the rest were far
// from it. Empty when both are zero, so a window whose depth and trades cover the same span keeps its recorded
// bytes -- and a window whose depth stops early says so on the line that reports how much depth arrived.
std::string trade_reference_suffix(uint64_t stale, uint64_t dislocated)
{
    std::string suffix;
    if (stale > 0) suffix += " stale_trades=" + std::to_string(stale);
    if (dislocated > 0) suffix += " dislocated_trades=" + std::to_string(dislocated);
    return suffix;
}

std::string trade_reference_suffix(const TradeReferenceSummary& summary)
{
    return trade_reference_suffix(summary.stale, summary.dislocated);
}

// A two-book run's prints are scored per book against that book's own midpoint, so the line reports the sum: one
// count per run, and the per-book split is not printed because a print belongs to the book whose symbol it carries.
std::string trade_reference_suffix(const MultiBook& books)
{
    uint64_t stale = 0;
    uint64_t dislocated = 0;
    for (const auto& leg : books.legs())
    {
        if (leg->pipeline == nullptr) continue;
        stale += leg->pipeline->trade_reference().stale;
        dislocated += leg->pipeline->trade_reference().dislocated;
    }
    return trade_reference_suffix(stale, dislocated);
}

std::string application_log_path(bool discard_output)
{
    if (!discard_output) return to_abs_path("logs/toy_quant.log");
#ifdef _WIN32
    return "NUL";
#else
    return "/dev/null";
#endif
}
}  // namespace

Application::Application(const AppConfig& cfg) : cfg_(cfg)
{
    // The v2 external model is a startup input, not a per-view lookup: a missing or corrupt bundle fails here, before
    // a single event is read, and names the file and the offending field. The parser has already refused it live.
    if (!cfg_.ml_flat_model_path.empty())
    {
        auto model = std::make_shared<toyquant::ml_toxicity::FlatModel>();
        std::string error;
        if (!model->load(cfg_.ml_flat_model_path, error))
            throw std::runtime_error("--ml-toxicity-flat-model: " + error);
        ml_flat_model_ = std::move(model);
    }
}

InstrumentSpec Application::instrument_for(const std::string& symbol) const
{
    // The symbol decides the instrument, through the one registry the rest of the program reads, so a new
    // market is an entry there rather than another branch here. A symbol with no entry is an error rather
    // than a default, because a default would quietly price the wrong tick with the wrong fee.
    InstrumentSpec instrument;
    if (!instrument_spec_of(symbol, instrument))
        throw std::invalid_argument("no instrument specification for L2 replay symbol: " + symbol);
    // The positional quantity scale is accepted on this path for the same command shape as the other modes
    // and then not applied: the instrument's own scale is the contract's, and every recorded run passes a
    // scale of one against a specification that carries a million, so honouring it would reprice the whole
    // corpus. The mode line prints the figure actually in force, which is what keeps the no-op visible.
    //
    // A different maker fee rate than the venue's, for the runs that ask what the fee would have had to be.
    if (cfg_.has_maker_fee_rate) instrument.maker_fee_rate = cfg_.maker_fee_rate;
    // The explicit taker rate for the phased-taker and kill-latch sensitivities (0 = the venue's own).
    if (cfg_.has_taker_fee_rate) instrument.taker_fee_rate = cfg_.taker_fee_rate;
    // And the account's own schedule, when a run names one. It is applied here, before the instrument reaches
    // the venue, the strategy and the pipeline, so all three price the schedule the mode line reports. The five
    // terms are the ones `InstrumentSpec` and `--fee-schedule` have in common, which is why they are listed one
    // by one: a term added to the flag's struct and not to the instrument prices the run without it while the
    // mode line reports it set, the failure `fee_schedule_of` exists to prevent in the other direction.
    if (cfg_.has_fee_schedule)
    {
        instrument.min_commission_per_order = cfg_.fee_schedule.min_commission_per_order;
        instrument.regulatory_fee_rate = cfg_.fee_schedule.regulatory_fee_rate;
        instrument.clearing_fee_per_share = cfg_.fee_schedule.clearing_fee_per_share;
        instrument.audit_fee_per_share = cfg_.fee_schedule.audit_fee_per_share;
        instrument.maker_rebate_per_share = cfg_.fee_schedule.maker_rebate_per_share;
        // The commission is applied only when the run named one, because the schedule's other terms default
        // to zero and this one's zero means "the venue's own rate" rather than "free": a run that named a
        // floor and nothing else must keep paying the instrument's commission, and a run that names a
        // commission is asking for a different tier than the registry's.
        if (cfg_.fee_schedule.has_commission_per_share)
            instrument.fee_per_share = cfg_.fee_schedule.commission_per_share;
    }
    apply_venue_tick(instrument);
    return instrument;
}

void Application::apply_venue_tick(InstrumentSpec& instrument) const
{
    if (!cfg_.has_venue_tick_size) return;
    if (std::abs(cfg_.venue_tick_size - instrument.tick_size) > 1e-12 * std::max(1.0, instrument.tick_size) &&
        !cfg_.venue_tick_ack)
        throw std::invalid_argument("--venue-tick-size differs from the compiled spec tick for " + instrument.symbol +
                                    "; pass --venue-tick-ack to acknowledge the override");
    // One effective-tick source: every tick reader (the book, the matcher, the validators, the strategy's quote grid
    // and its bps conversion) reads the resolved InstrumentSpec, so replacing its tick here moves all of them
    // together. A run that names no override keeps the compiled spec tick and every recorded number.
    instrument.tick_size = cfg_.venue_tick_size;
}

void Application::log_venue_tick(Logger& logger, const std::string& symbol) const
{
    if (!cfg_.has_venue_tick_size) return;
    InstrumentSpec compiled;
    const bool known = instrument_spec_of(symbol, compiled);
    const double tolerance = known ? 1e-12 * std::max(1.0, compiled.tick_size) : 0.0;
    if (known && std::abs(cfg_.venue_tick_size - compiled.tick_size) > tolerance)
        logger.log("[TICK] WARNING compiled spec tick=", compiled.tick_size, " differs from supplied venue tick=",
                   cfg_.venue_tick_size, " symbol=", symbol, " -> effective tick=", cfg_.venue_tick_size,
                   " (book, matcher, validators, quote grid, bps conversion)");
    else
        logger.log("[TICK] explicit venue tick=", cfg_.venue_tick_size, " symbol=", symbol,
                   " matches the compiled spec tick");
}

StrategyFactoryConfig Application::strategy_config(const InstrumentSpec& instrument, bool clock_ms) const
{
    return StrategyFactoryConfig{
        .instrument = &instrument,
        .order_size_override = cfg_.order_size_override,
        .inventory_limit_override = cfg_.inventory_limit_override,
        .skew_limit = cfg_.skew_limit,
        .reduce_only_exit = cfg_.reduce_only_exit,
        .base_spread_ticks_override = cfg_.base_spread_ticks,
        .base_spread_bps = cfg_.base_spread_bps,
        // The bps rule's floor is the recorded two ticks by default; an explicit effective venue tick uses the
        // one-tick minimum (and the fine-tick grid snap tolerance) so a bps target worth one tick is not doubled.
        .explicit_venue_tick = cfg_.has_venue_tick_size,
        .target_notional_usd = cfg_.target_notional_usd,
        .usd_cap_k = cfg_.usd_cap_k,
        .own_share_cap = cfg_.own_share_cap,
        .q_med_window_sec = cfg_.q_med_window_sec,
        .skew_curve = cfg_.skew_curve,
        .skew_power = cfg_.skew_power,
        .skew_knee_frac = cfg_.skew_knee_frac,
        .linear_skew_off = cfg_.linear_skew_off,
        .delta0_spread = cfg_.delta0_spread,
        .l5_guard = cfg_.l5_guard,
        .l5_margin_bps = cfg_.l5_margin_bps,
        .l5_capture_ticks = cfg_.l5_capture_ticks,
        .dyn_budget = cfg_.dyn_budget,
        .dyn_budget_vol_ref_bps = cfg_.dyn_budget_vol_ref_bps,
        .dyn_budget_lo = cfg_.dyn_budget_lo,
        .dyn_budget_hi = cfg_.dyn_budget_hi,
        .dyn_budget_activate_inventory = cfg_.dyn_budget_activate == "inventory",
        .dyn_budget_activate_inv_frac = cfg_.dyn_budget_activate_inv_frac,
        .dyn_budget_keep_skew_at_l0 = cfg_.dyn_budget_keep_skew_at_l0,
        .onesided_inventory_frac = cfg_.onesided_inventory_frac,
        .layer_gate_pos_frac = cfg_.layer_gate_pos_frac,
        .aging_add_stop_s = cfg_.aging_add_stop_s,
        .aging_walk_s = cfg_.aging_walk_s,
        .aging_taker_s = cfg_.aging_taker_s,
        .aging_taker_slice_ct = cfg_.aging_taker_slice_ct,
        .aging_add_stop_mode = cfg_.aging_add_stop_mode,
        .clip_taper_p = cfg_.clip_taper_p,
        .aging_add_stop_min_adverse_bps = cfg_.aging_add_stop_min_adverse_bps,
        .aging_add_stop_diffusion_k = cfg_.aging_add_stop_diffusion_k,
        .aging_add_stop_min_s = cfg_.aging_add_stop_min_s,
        .aging_add_stop_max_s = cfg_.aging_add_stop_max_s,
        .aging_add_stop_tick_scale = cfg_.aging_add_stop_tick_scale,
        .aging_add_stop_clock = cfg_.aging_add_stop_clock,
        .aging_budget_u_s = cfg_.aging_budget_u_s,
        .aging_budget_taper_p = cfg_.aging_budget_taper_p,
        .aging_budget_taper_min = cfg_.aging_budget_taper_min,
        .aging_budget_clock = cfg_.aging_budget_clock,
        .aging_budget_tick_scale = cfg_.aging_budget_tick_scale,
        .aging_activity_short_s = cfg_.aging_activity_short_s,
        .aging_activity_median_s = cfg_.aging_activity_median_s,
        .aging_activity_lo = cfg_.aging_activity_lo,
        .aging_activity_hi = cfg_.aging_activity_hi,
        .state_taker_u_safe = cfg_.state_taker_u_safe,
        .state_taker_t = cfg_.state_taker_t,
        .state_taker_slice_frac = cfg_.state_taker_slice_frac,
        .state_taker_walk_ticks = cfg_.state_taker_walk_ticks,
        .state_taker_passive_ticks = cfg_.state_taker_passive_ticks,
        .state_taker_rv_mult = cfg_.state_taker_rv_mult,
        .state_taker_move_ticks = cfg_.state_taker_move_ticks,
        .state_taker_move_window_s = cfg_.state_taker_move_window_s,
        .layer_frac = cfg_.layer_frac,
        .close_give_ct_on = cfg_.close_give_ct_on,
        .close_give_ct_off = cfg_.close_give_ct_off,
        .close_give_ticks = cfg_.close_give_ticks,
        .cancel_adds_ct_on = cfg_.cancel_adds_ct_on,
        .cancel_adds_ct_off = cfg_.cancel_adds_ct_off,
        .high_price_short_cap_price = cfg_.high_price_short_cap_price,
        .high_price_short_cap_frac = cfg_.high_price_short_cap_frac,
        .high_price_short_cap_dwell_ms = cfg_.high_price_short_cap_dwell_ms,
        .throttle_adverse_bps = cfg_.throttle_adverse_bps,
        .throttle_units = cfg_.throttle_units,
        .layer_step_bps = cfg_.layer_step_bps,
        .amend_instead_of_cancel = cfg_.amend_instead_of_cancel,
        .amend_deadband_ticks = cfg_.amend_deadband_ticks,
        .amend_on_toxicity = cfg_.amend_on_toxicity,
        .toxicity_imbalance = cfg_.toxicity_imbalance,
        .signal_mode = cfg_.signal_mode,
        .depth_shift_bps = cfg_.depth_shift_bps,
        .log_fair_ref = cfg_.log_fair_ref,
        .inventory_tier_frac = cfg_.inventory_tier_frac,
        .inventory_tier_bps = cfg_.inventory_tier_bps,
        .flow_guard = cfg_.flow_guard,
        .trade_window = cfg_.trade_window,
        .toxicity_flow_threshold = cfg_.toxicity_flow_threshold,
        .wind_down_skew_minutes = cfg_.wind_down_skew_minutes,
        .wind_down_end_minute = cfg_.wind_down_end_minute,
        .wind_down_skew_ticks = cfg_.wind_down_skew_ticks,
        .wind_down_adverse_bps = cfg_.wind_down_adverse_bps,
        .max_hold_seconds = cfg_.max_hold_seconds,
        .hold_skew_ticks = cfg_.hold_skew_ticks,
        .as_skew_bps = cfg_.as_skew_bps,
        .as_skew_ticks = cfg_.as_skew_ticks,
        .session_start_minute = cfg_.session_start_minute,
        .max_depth_ratio = cfg_.max_depth_ratio,
        .depth_ladder_max = cfg_.depth_ladder_max,
        .trend_signal_burst = cfg_.trend_signal_burst,
        .trend_burst_ticks = cfg_.trend_burst_ticks,
        .trend_burst_window_ms = cfg_.trend_burst_window_ms,
        .trend_burst_obi = cfg_.trend_burst_obi,
        .trend_burst_hold_views = cfg_.trend_burst_hold_views,
        .pause_ticks_per_second = cfg_.pause_ticks_per_second,
        .pause_bps_per_second = cfg_.pause_bps_per_second,
        .inventory_shift_ticks_override = cfg_.inventory_shift_ticks,
        .refresh_price_ticks_override = cfg_.refresh_price_ticks_override,
        .refresh_price_bps = cfg_.refresh_price_bps,
        .edge_cover_ticks_override = cfg_.edge_cover_ticks,
        .markout_cover = cfg_.markout_cover,
        .flatten_band_units = cfg_.flatten_band,
        .min_spread_ticks_override = cfg_.min_spread_ticks,
        .max_spread_ticks_override = cfg_.max_spread_ticks,
        .wall_gate_ms = cfg_.wall_gate_ms,
        .wall_gate_binary = cfg_.wall_gate_binary,
        .wall_gate_norm_raw = cfg_.wall_gate_norm_raw,
        .single_sided_enter = cfg_.single_sided_enter,
        .single_sided_exit = cfg_.single_sided_exit,
        .hawkes_tau_ms = cfg_.hawkes_tau_ms,
        .hawkes_ratio = cfg_.hawkes_ratio,
        .hawkes_move_bps = cfg_.hawkes_move_bps,
        .hawkes_hold_ms = cfg_.hawkes_hold_ms,
        .obi_adverse_threshold = cfg_.obi_adverse_threshold,
        .obi_adverse_ticks = cfg_.obi_adverse_ticks,
        .obi_cancel_threshold = cfg_.obi_cancel_threshold,
        .jump_window_ms = cfg_.jump_window_ms,
        .jump_ticks = cfg_.jump_ticks,
        .jump_cooldown_ms = cfg_.jump_cooldown_ms,
        .jump_bps = cfg_.jump_bps,
        .jump_bps_per_tick = cfg_.jump_bps_per_tick,
        .jump_directional = cfg_.jump_directional,
        .jump_safe_reprice = cfg_.jump_safe_reprice,
        .reduce_only_offset_ticks = cfg_.reduce_only_offset_ticks,
        .reduce_only_taker_after_s = cfg_.reduce_only_taker_after_s,
        .as_skew_steady = cfg_.as_skew_steady,
        .as_skew_vol_scale_ref = cfg_.as_skew_vol_scale_ref,
        .as_skew_vol_scale_ref_bps = cfg_.as_skew_vol_scale_ref_bps,
        .as_skew_inward_round = cfg_.as_skew_inward_round,
        .depth_depletion_pct = cfg_.depth_depletion_pct,
        .depth_depletion_ticks = cfg_.depth_depletion_ticks,
        .depth_depletion_ttl_ms = cfg_.depth_depletion_ttl_ms,
        .ml_toxicity_quantile = cfg_.ml_toxicity_quantile,
        .ml_toxicity_ticks = cfg_.ml_toxicity_ticks,
        .ml_toxicity_ttl_ms = cfg_.ml_toxicity_ttl_ms,
        .ml_toxicity_per_view = cfg_.ml_toxicity_per_view,
        .ml_toxicity_inventory_frac = cfg_.ml_toxicity_inventory_frac,
        .ml_toxicity_model = cfg_.ml_toxicity_model,
        .ml_feature_sink = ml_feature_sink_for(cfg_.ml_feature_dump, cfg_.ml_feature_dump_every),
        .ml_toxicity_band_lo_pct = cfg_.ml_toxicity_band_lo_pct,
        .ml_toxicity_band_hi_pct = cfg_.ml_toxicity_band_hi_pct,
        .ml_toxicity_extreme_taker = cfg_.ml_toxicity_extreme_taker,
        .ml_flat_model = ml_flat_model_,
        .volume_skew = cfg_.volume_skew,
        .advance_debounce_ms = cfg_.advance_debounce_ms,
        .close_side_ticks_override = cfg_.close_side_ticks,
        .close_floor_ticks_override = cfg_.close_floor_ticks,
        .close_floor_frac_override = cfg_.close_floor_frac,
        .exit_size_frac_override = cfg_.exit_size_frac,
        .exit_state_ticks_override = cfg_.exit_state_ticks,
        .exit_state_frac_override = cfg_.exit_state_frac,
        .entry_widen_ticks_override = cfg_.entry_widen_ticks,
        .entry_widen_frac_override = cfg_.entry_widen_frac,
        .state_routed_exit = cfg_.state_routed_exit,
        .state_routed_no_taker = cfg_.state_routed_no_taker,
        .extra_layers = cfg_.extra_layers,
        .trend = cfg_.trend,
        .trend_entry = cfg_.trend_entry,
        .execution = StrategyFactoryConfig::ExecutionParams{
            .side = cfg_.parent_side,
            .quantity = cfg_.parent_quantity,
            // The replay path's clock is milliseconds, so its deadline and post timeout are converted here
            // rather than in the strategy; the live path already counts microseconds.
            .horizon_us = clock_ms ? cfg_.parent_horizon_us / 1'000 : cfg_.parent_horizon_us,
            .algo = execution_algo_of(cfg_.algo),
            .slices = cfg_.algo_slices,
            .participation = cfg_.algo_participation,
            .post_first = cfg_.algo_entry == "post",
            .post_timeout_us = cfg_.algo_post_timeout_seconds * (clock_ms ? 1'000 : 1'000'000)}};
}

MatchingEngineConfig Application::engine_config(const InstrumentSpec& instrument) const
{
    // `--queue-seed=0` means "use the default seed", which is why that decision lives here rather than in the
    // parser: the flag's zero is this mapping's business, and there is one mapping for both modes that build
    // an engine from these flags.
    //
    // `cancel_delay_events = 1` is the one field here that no flag sets. It is the original event-counted
    // cancel delay that `cancel_latency_us` was added underneath, and every recorded run has carried it; it
    // used to be a bare `1` as the third argument of the engine's parameter list, which is a value nobody
    // could read. Moving these into a struct without it is what the gate caught: every L2 and L1 number moved
    // the moment the one-event delay was dropped.
    return MatchingEngineConfig{
        .cancel_delay_events = 1,
        .queue_model = cfg_.queue_model,
        .queue_lump_chunks = cfg_.queue_lump_chunks,
        .queue_seed = cfg_.queue_seed == 0 ? kDefaultQueueSeed : cfg_.queue_seed,
        .arrival_share = cfg_.arrival_share,
        .order_latency_us = cfg_.order_latency_us,
        .cancel_latency_us = cfg_.cancel_latency_us,
        .lot_size = instrument.lot_size,
        .min_order_quantity = instrument.min_order_quantity,
        .participation_limit = cfg_.participation_limit,
    };
}

void Application::configure_logger(Logger& logger) const
{
    if (cfg_.discard_output) logger.set_enabled(false);
}

Application::OutputFiles Application::open_output_files(const std::string& source,
                                                       const std::string& source_type) const
{
    const std::string orders_file = to_abs_path("data/runtime/orders.csv");
    const std::string trades_file = to_abs_path("data/runtime/trades.csv");
    const auto output_dir = std::filesystem::path(orders_file).parent_path();
    std::error_code ec;
    std::filesystem::create_directories(output_dir, ec);
    if (ec)
    {
        throw std::runtime_error("failed to create output directory '" + output_dir.string() +
                                 "': " + ec.message());
    }

    const std::string output_target = cfg_.discard_output
#ifdef _WIN32
                                          ? "NUL"
#else
                                          ? "/dev/null"
#endif
                                          : orders_file;
    const std::string trades_target = cfg_.discard_output
#ifdef _WIN32
                                          ? "NUL"
#else
                                          ? "/dev/null"
#endif
                                          : trades_file;
    OutputFiles files{std::ofstream(output_target), std::ofstream(trades_target)};
    if (!files.orders.is_open() || !files.trades.is_open())
    {
        throw std::runtime_error("failed to open runtime output files in '" + output_dir.string() +
                                 "'");
    }
    if (!cfg_.discard_output)
    {
        files.orders << "# " << source_type << "=" << source << "\n";
        files.trades << "# " << source_type << "=" << source << "\n";
        files.orders << "ts,symbol,side,price,quantity,order_id\n";
        files.trades << "ts,symbol,side,price,quantity,order_id,liquidity_role,fee\n";
    }
    return files;
}

Logger Application::make_logger() const
{
    Logger logger(application_log_path(cfg_.discard_output));
    configure_logger(logger);
    return logger;
}

void Application::apply_pipeline_limits(Pipeline& pipeline) const
{
    pipeline.set_position_limit(cfg_.position_limit);
    pipeline.set_hard_exposure_limit_usd(cfg_.max_exposure_usd);
    pipeline.set_kill_switch_loss_usd(cfg_.kill_switch_loss_usd);
    pipeline.set_kill_switch_reduce_only(cfg_.kill_switch_reduce_only);
    pipeline.set_fat_finger_bps(cfg_.fat_finger_bps);
    pipeline.set_order_rate_limit(cfg_.max_orders_per_second, cfg_.order_burst);
    pipeline.set_time_in_force(cfg_.time_in_force, cfg_.time_in_force_set);
    // The venue's own rule rather than the strategy's, so it is applied here with the other order-path settings.
    pipeline.set_post_only(cfg_.post_only);
    pipeline.set_trace_order(cfg_.trace_order);
}

int Application::run() const
{
    switch (cfg_.mode)
    {
        case AppMode::LegacyCsv:
            run_legacy_csv_mode();
            return 0;
        case AppMode::LegacyUdp:
            run_legacy_udp_mode();
            return 0;
        case AppMode::Replay:
            run_replay_mode();
            return 0;
        case AppMode::L2Replay:
        case AppMode::WebSocket:
            // One delivery path for both: the live session is the replay with its readers swapped for
            // the socket, so the two modes differ only in where the market events come from. A replay given a
            // second book is the same path with two of everything except the account, which is why it is a
            // branch here rather than a mode of its own.
            if (!cfg_.symbol_b.empty())
            {
                run_multi_book_mode();
                return 0;
            }
            return run_l2_session_mode();
        case AppMode::Carry:
            run_carry_mode();
            return 0;
    }
    return 1;
}

void Application::run_carry_mode() const
{
    // The venue's fee schedule comes from the instrument specification, looked up by symbol, so a carry
    // cannot be priced with a rate the command line invented.
    InstrumentSpec venue_a;
    InstrumentSpec venue_b;
    if (!instrument_spec_of(cfg_.symbol, venue_a))
        throw std::invalid_argument("no instrument specification for carry symbol: " + cfg_.symbol);
    if (!instrument_spec_of(cfg_.symbol_b, venue_b))
        throw std::invalid_argument("no instrument specification for carry symbol: " + cfg_.symbol_b);

    Logger logger = make_logger();
    logger.log("[Mode: Carry] leg_a=", cfg_.symbol, " ", to_abs_path(cfg_.path_or_port),
               " leg_b=", cfg_.symbol_b, " ", to_abs_path(cfg_.funding_b_path),
               " notional_usd=", cfg_.carry_notional_usd,
               " long=", cfg_.carry_leg_a_long ? "a" : "b");

    CarryConfig config;
    config.leg_a = CarryLeg{
        .instrument = venue_a,
        .rates = read_funding_rate_series(to_abs_path(cfg_.path_or_port), cfg_.symbol),
        .long_side = cfg_.carry_leg_a_long};
    config.leg_b = CarryLeg{
        .instrument = venue_b,
        .rates = read_funding_rate_series(to_abs_path(cfg_.funding_b_path), cfg_.symbol_b),
        .long_side = !cfg_.carry_leg_a_long};
    config.notional_usd = cfg_.carry_notional_usd;
    // No orders and no trades file: the position is stated rather than matched against a book, and the
    // report is the whole output.
    logger.log(run_carry(std::move(config)).to_log_string());
}

void Application::run_legacy_csv_mode() const
{
    const std::string csv_file = to_abs_path(cfg_.path_or_port);
    Logger logger = make_logger();
    logger.log("[Mode: Legacy CSV] Opening: ", csv_file, " (delay: ", cfg_.delay,
               "ms) strategy=", cfg_.strategy_name);

    auto output_files = open_output_files(csv_file);
    OrderBook order_book;
    auto strategy = make_strategy(cfg_.strategy_name);
    MatchingEngine engine;
    Portfolio portfolio;
    Pipeline pipeline(output_files.orders, output_files.trades, *strategy, engine, portfolio);
    legacy::TickPipeline tick_pipeline(pipeline, order_book, order_book, engine);
    pipeline.set_collateral(cfg_.starting_cash_usd, 0.0);
    apply_pipeline_limits(pipeline);
    CsvFeed feed(
        csv_file, [&](const legacy::Tick& tick) { tick_pipeline.process(tick); }, cfg_.delay,
        &logger);
    feed.run();
    logger.log(pipeline.summary().to_log_string());
}

void Application::run_replay_mode() const
{
    // The specification comes from the symbol rather than from a fixed BTCUSDT default, because this path now
    // carries three symbols of one venue whose ticks differ by a factor of ten thousand.
    InstrumentSpec instrument;
    if (!instrument_spec_of(cfg_.symbol, instrument))
        throw std::invalid_argument("no instrument specification for replay symbol: " + cfg_.symbol);
    // The explicit effective venue tick (replay-only) replaces the compiled spec tick on this path too.
    apply_venue_tick(instrument);
    // The positional scale overrides the venue's own lot step; without one, the step is what makes a unit mean
    // the same thing on every symbol.
    if (cfg_.has_quantity_scale) instrument.quantity_scale = cfg_.quantity_scale;
    // The venue's fee schedule unless a run asks for a different one. The override exists for the fee
    // question, so it is echoed in the mode line rather than left for a reader to infer from the numbers.
    if (cfg_.has_maker_fee_rate) instrument.maker_fee_rate = cfg_.maker_fee_rate;
    if (cfg_.has_taker_fee_rate) instrument.taker_fee_rate = cfg_.taker_fee_rate;
    const std::string trades_file = to_abs_path(cfg_.path_or_port);
    const std::string quotes_file = to_abs_path(cfg_.quotes_path);
    Logger logger = make_logger();
    log_venue_tick(logger, cfg_.symbol);
    logger.log("[Mode: Replay] trades=", trades_file, " quotes=", quotes_file,
               " symbol=", cfg_.symbol, " quantity_scale=", instrument.quantity_scale,
               " strategy=", cfg_.strategy_name, " maker_fee_rate=", instrument.maker_fee_rate);

    const std::string source = "binance;trades=" + trades_file + ";quotes=" + quotes_file +
                               ";symbol=" + cfg_.symbol +
                               ";tick_size=" + std::to_string(instrument.tick_size) +
                               ";quantity_scale=" + std::to_string(instrument.quantity_scale) +
                               ";maker_fee=" + std::to_string(instrument.maker_fee_rate) +
                               ";taker_fee=" + std::to_string(instrument.taker_fee_rate);

    auto output_files = open_output_files(source, "source_market_data");
    // The L1 tuning knobs keep their defaults here; only the sizing is settable from the command
    // line, because the instrument's quantity scale is not an economic scale for a contract.
    // The replay path shared the strategies' configuration with the live path but kept a stale copy of the
    // mapping: four settings (skew limit, reduce-only exit, markout cover, flatten band) were not read here, so a
    // replay that named them ran with the defaults. The one mapping now takes the clock unit as its difference.
    auto strategy = make_strategy(cfg_.strategy_name, strategy_config(instrument, true));
    MatchingEngine engine(instrument.tick_size, fee_schedule_of(instrument),
                          engine_config(instrument));
    Portfolio portfolio(instrument.quantity_scale, cfg_.starting_cash_usd, instrument.unit_notional_usd,
                        instrument.multiplier);
    Pipeline pipeline(output_files.orders, output_files.trades, *strategy, engine, portfolio,
                      instrument.tick_size);
    // The replay path reports the same collateral and quantity scale as the L2 path, so its exposure
    // and edge figures are in dollars rather than in raw instrument units.
    pipeline.set_collateral(cfg_.starting_cash_usd, instrument.unit_notional_usd, instrument.quantity_scale,
                            instrument.multiplier);
    pipeline.set_metrics(cfg_.metrics);
    pipeline.set_markout_horizon(cfg_.markout_horizon);
    // An execution run also works on this path: the touch is all a crossing child needs, and the parent's
    // clock lives in the one place both paths advance the midpoint. The L1 readers keep the venue's
    // millisecond event time while the L2 path carries microseconds, so both the strategy's deadline and the
    // measurement's are converted into this path's own clock here, and `ticks_per_second` tells the report
    // which unit it got.
    if (cfg_.has_parent)
        pipeline.set_parent_order(cfg_.parent_side, cfg_.parent_quantity,
                                  cfg_.parent_horizon_us / 1'000, 1'000);
    apply_pipeline_limits(pipeline);
    // The funding series is optional and owned here, because the pipeline only borrows it. A file that names
    // no settlement for this instrument is an error rather than an empty input, since a wrong symbol would
    // otherwise look like an instrument that never paid funding.
    FundingRateSeries funding_series;
    if (!cfg_.funding_rates_path.empty())
    {
        funding_series = read_funding_rate_series(to_abs_path(cfg_.funding_rates_path), instrument.symbol);
        if (funding_series.empty())
            throw std::invalid_argument("no funding settlements for " + instrument.symbol + " in " +
                                        cfg_.funding_rates_path);
        pipeline.set_funding_rates(&funding_series);
    }
    // The replay can end holding a position, so the reported equity has to include its mark to
    // market. Every other mode already does this; the L1 replay used to leave equity and
    // unrealized PnL at zero no matter what the position was.
    double final_mid = 0.0;
    ReplayFeed feed(
        make_market_data_readers("binance", trades_file, quotes_file, instrument),
        [&](const MarketEvent& event)
        {
            if (const auto* quote = std::get_if<BboQuote>(&event))
            {
                // The last *valid* midpoint, not the last one: a quote with no bid or no offer is not a mark.
                if (quote->bid_price > 0.0 && quote->ask_price > 0.0)
                    final_mid = (quote->bid_price + quote->ask_price) / 2.0;
            }
            pipeline.process_event(event);
        },
        cfg_.delay);
    feed.run();
    if (final_mid > 0.0) portfolio.mark_to_market({{cfg_.symbol, final_mid}});
    const auto& validation = feed.validation_summary();
    logger.log("[DATA] status=", validation.has_soft_issues() ? "warning" : "ok",
               " events=", validation.events, " trades=", validation.trades,
               " quotes=", validation.quotes, " trades_without_bbo=", validation.trades_without_bbo,
               " stale_trades=", validation.stale_trades,
               " dislocated_trades=", validation.dislocated_trades,
               " max_bbo_age_ms=", validation.max_bbo_age_ms,
               " max_trade_deviation_bps=", validation.max_trade_deviation_bps);
    logger.log(pipeline.summary().to_log_string());
}

int Application::run_l2_session_mode() const
{
    // A live session and a file replay differ only in where their readers come from, so one shared core owns
    // both: `L2Session` is the pipeline and the consumer, and the four objects around it own the source, the
    // live venue, the close-out and the recordings. This method is the construction order and the error
    // propagation, nothing else.
    const bool live = cfg_.mode == AppMode::WebSocket;
    // The symbol decides the instrument, through the registry and the two flags that re-price it; see
    // `instrument_for`. A symbol with no entry is an error rather than a default, because a default would
    // quietly price the wrong tick with the wrong fee.
    const InstrumentSpec instrument = instrument_for(cfg_.symbol);
    Logger logger = make_logger();
    log_venue_tick(logger, cfg_.symbol);
    ReplayDriver replay(cfg_, instrument, logger, live);
    replay.resolve_inputs();
    LiveVenueDriver live_driver(cfg_, instrument, logger, live);
    if (live)
        live_driver.log_mode_line();
    else
        replay.log_mode_line();

    // The source string names where the runtime files came from, so a live session records its
    // endpoint where a replay records its two files.
    const std::string source =
        live ? std::string("websocket;endpoint=") + cfg_.ws_host + ":" +
                   std::to_string(cfg_.ws_port) + ";symbol=" + cfg_.symbol +
                   ";tick_size=" + std::to_string(instrument.tick_size)
             : replay.format() + ";trades=" + replay.trades_file() + ";depth=" + replay.depth_file() +
                   ";symbol=" + cfg_.symbol +
                   ";tick_size=" + std::to_string(instrument.tick_size);
    auto output_files = open_output_files(source, "source_l2_market_data");
    L2OrderBook l2_book(instrument.tick_size);
    auto strategy = make_strategy(cfg_.strategy_name, strategy_config(instrument));
    // The calibration oracle: read-only, per symbol; a missing config disables it with a named reason. The config's
    // sha256 is logged and, when --calib-hash names the deploy manifest's value, asserted at load.
    toyquant::calib::CalibOracle calib_oracle;
    std::string calib_sha;
    {
        const std::string calib_path =
            cfg_.calib_config.empty() ? std::string("config/calib/") + cfg_.symbol + ".json" : cfg_.calib_config;
        std::ifstream calib_file(calib_path, std::ios::binary);
        if (calib_file)
        {
            const std::string bytes((std::istreambuf_iterator<char>(calib_file)), std::istreambuf_iterator<char>());
            calib_sha = venue_auth::sha256_hex(bytes);
        }
        const toyquant::calib::CalibMode calib_mode = cfg_.calib_mode == "off" ? toyquant::calib::CalibMode::Off
            : cfg_.calib_mode == "require" ? toyquant::calib::CalibMode::Require : toyquant::calib::CalibMode::Auto;
        calib_oracle.load(calib_path, calib_mode, calib_sha, cfg_.calib_expected_hash);
    }
    strategy->set_calib_oracle(calib_oracle.enabled() ? &calib_oracle : nullptr);
    if (calib_oracle.enabled())
    {
        const auto& p = calib_oracle.provenance();
        logger.log("[CALIB] enabled symbol=", p.symbol, " cfg=", p.config_sha256.substr(0, 8),
                   " win=", p.window_start, "..", p.window_end);
    }
    else
    {
        logger.log("[CALIB] disabled symbol=", cfg_.symbol, " reason=", calib_oracle.reason());
    }
    MatchingEngine engine(instrument.tick_size, fee_schedule_of(instrument),
                          engine_config(instrument));
    // The live order leg: with --live-orders the venue is the relay's order channel instead of the in-process
    // matcher. The adapter is an `IMatchingEngine` like the other two, so the broker, the recorder and the gateway
    // above it are unchanged -- which is the claim ADR 0005 decision 1 made, and this is the line that cashes it.
    live_driver.start_order_leg();

    TickRecorder recorder(cfg_);
    L2Session session(cfg_, instrument, logger, l2_book, output_files.orders, output_files.trades,
                      *strategy, engine, live_driver, recorder);
    // A recorded order leg as the venue, the broker, the order recorder and the gateway: the chain is shared by
    // both paths, because a replay of a recorded leg is the same order path with a different engine inside it.
    session.build_order_path();
    // The dirty lock's lifecycle, inverted (owner 2026-12-11 P1): the engine writes it when it starts quoting and
    // removes it only after a clean at=end recon with a flat position. A SIGKILL therefore leaves the marker that makes
    // the next window's liquidity gate skip until an operator flattens and unlocks; the host wrapper's own write stays
    // as the duplicate it always was. The path is computed before the start split because both paths need it.
    const char* seat_env = std::getenv("TOYQUANT_SEAT");
    const std::string live_seat = seat_env != nullptr ? seat_env : "";
    std::string dirty_lock_path;
    if (live_driver.enabled() && !live_seat.empty() && !cfg_.runtime_json_path.empty())
    {
        const std::filesystem::path runtime_dir = std::filesystem::path(cfg_.runtime_json_path).parent_path();
        dirty_lock_path = (runtime_dir / "locks" / (live_seat + ".dirty")).string();
    }
    // Phase 3 (stateless Exchange-SSOT start): the adopted start replaces the flat open on a live order leg when
    // `--starting-position=venue-adopted` (a ws-only key that needs `--live-orders` and `--starting-cash=venue`). The
    // default `flat` runs the original block below unchanged -- same log lines, same venue queries, same orders.
    const bool adopted_start = live && live_driver.enabled() && cfg_.starting_position == "venue-adopted";
    double starting_cash_usd = cfg_.starting_cash_usd;
    // Held for the whole session (declared here, outside the branch): the adopted start's lock is released only when
    // this function returns, so a second start refuses while the first is running.
    StartFlock start_lock;
    if (adopted_start)
    {
        // Preconditions, all fail-closed and all before the first cancel: no HALTED lock for today, no existing dirty
        // lock (never overwritten -- the operator unlocks after human verification), and the exclusive start lock so
        // neither a manual start nor the unit can interleave two cancel/adopt sequences. A refusal here leaves the
        // venue untouched: no cancel, no adoption, no flatten. The seat identity (`TOYQUANT_SEAT`) and the runtime
        // path are what name the HALTED/dirty/start-lock files: an adopted start without them would skip every lock
        // check, so it refuses instead of adopting unguarded.
        if (live_seat.empty() || dirty_lock_path.empty())
        {
            logger.log("[GATE] refusing adopted start: TOYQUANT_SEAT and --runtime-json are required to name the "
                       "HALTED/dirty/start-lock files; no cancel was issued");
            throw std::runtime_error("at=start position-adopt refused: TOYQUANT_SEAT and --runtime-json are required");
        }
        const int64_t now_ms = wall_clock_ms();
        if (!live_seat.empty())
        {
            const std::string halted_lock = halted_lock_path(live_state_dir(), live_seat, now_ms);
            if (halted_lock_present(halted_lock))
            {
                logger.log("[GATE] refusing adopted start: HALTED lock ", halted_lock,
                           " is present; verify the venue and run --ops unlock, no cancel was issued");
                throw std::runtime_error("at=start position-adopt refused: HALTED lock present (" + halted_lock + ")");
            }
        }
        if (!dirty_lock_path.empty())
        {
            std::error_code code;
            if (std::filesystem::exists(dirty_lock_path, code) && !code)
            {
                logger.log("[GATE] refusing adopted start: dirty lock ", dirty_lock_path,
                           " is present (the previous run's end recon was not clean); verify and run --ops unlock, no "
                           "cancel was issued");
                throw std::runtime_error("at=start position-adopt refused: dirty lock present (" + dirty_lock_path + ")");
            }
        }
        if (!dirty_lock_path.empty())
        {
            const std::filesystem::path runtime_dir = std::filesystem::path(cfg_.runtime_json_path).parent_path();
            const std::string start_lock_path = (runtime_dir / "locks" / (live_seat + ".start")).string();
            std::string lock_error;
            if (!start_lock.acquire(start_lock_path, lock_error))
            {
                logger.log("[GATE] refusing adopted start: ", lock_error);
                throw std::runtime_error("at=start position-adopt refused: " + lock_error);
            }
            logger.log("[START] step=position-adopt start-lock=", start_lock_path);
        }
        // The sequence: capability probe (read-only) -> instrument-scoped cancel loop -> pending 0 -> two stable q
        // reads with a pending re-check -> opening equity -> bound -> adoption values. Any unknown/over-bound refuses
        // before a quote, with no flatten; `adopt_over_cap: drain` instead adopts closing-side-only, never flips.
        AdoptStartResult adopted;
        try
        {
            adopted = live_driver.adopt_start();
        }
        catch (const std::exception& refusal)
        {
            // A refused adopted start writes the dirty lock with its reason (an existing lock was refused above and is
            // never overwritten), so the next window's liquidity gate skips until an operator has verified the venue
            // state and unlocked. No adoption happened, nothing was flattened, and only this instrument's own pending
            // loop (if any) ran before the refusal.
            if (!dirty_lock_path.empty())
            {
                std::string lock_error;
                if (write_halted_lock(dirty_lock_path,
                                      std::string("adopted start refused: ") + refusal.what(), lock_error))
                    logger.log("[GATE] dirty lock written ", dirty_lock_path, " (adopted start refused)");
                else
                    logger.log("[GATE] could not write the dirty lock: ", lock_error);
            }
            throw;
        }
        starting_cash_usd = adopted.opening_equity_usd;
        // The ledger opens on the venue equity read at adoption; the venue's own equity is the opening cash, and the
        // position is booked at the adoption mark with entry_fees = 0 (the pre-adoption PnL is inside opening cash).
        session.open_portfolio(starting_cash_usd);
        // The adoption moment is the wall clock at which the basis was taken: the strategy's aging/hold clocks and the
        // ledger's entry timestamp are seeded there, so a pre-existing position gets a fresh full window.
        session.adopt_start_position(adopted.q_units, adopted.mark_px, adopted.avg_px,
                                     static_cast<uint64_t>(wall_clock_ms()), adopted.drain);
        // The dirty lock is written after the adoption succeeds and before the first quote, as on the flat path.
        if (!dirty_lock_path.empty())
        {
            std::string error;
            if (write_halted_lock(dirty_lock_path,
                                  "session started; removed only by a clean end recon with a flat position", error))
                logger.log("[GATE] dirty lock written ", dirty_lock_path);
            else
                logger.log("[GATE] could not write the dirty lock: ", error);
        }
    }
    else
    {
        // The flat path, unchanged: the ledger opens on `--starting-cash` (or the venue's equity), a resumed session
        // resolves its snapshot, and the at=start position break refuses a carried position (owner 2026-12-11).
        // The cash the ledger opens with. `--starting-cash=venue` asks the account instead of the operator, and a
        // venue that does not answer is a run that would open on a guess.
        starting_cash_usd = live_driver.starting_cash();
        session.open_portfolio(starting_cash_usd);
        // A resumed session puts the account back where the previous process left it and resolves every order that
        // snapshot listed against the venue, before this process quotes anything.
        session.resume_from_snapshot();
        // The venue's account against the ledger's opening balance, before anything is quoted.
        if (live_driver.enabled()) live_driver.log_start_recon(session.portfolio(), starting_cash_usd);
        // The at=start position break is a refusal, not a warning (owner 2026-12-11): the ledger would open flat over a
        // venue position the cap and kill switch cannot see. The dirty lock makes the next window's liquidity gate skip
        // until an operator flattens and unlocks; the non-zero exit makes OnFailure mail the failure.
        if (!dirty_lock_path.empty())
        {
            std::string error;
            if (write_halted_lock(dirty_lock_path, "session started; removed only by a clean end recon with a flat position", error))
                logger.log("[GATE] dirty lock written ", dirty_lock_path);
            else
                logger.log("[GATE] could not write the dirty lock: ", error);
        }
        if (live_driver.enabled() && live_driver.start_position_break())
        {
            if (!dirty_lock_path.empty())
            {
                std::string error;
                if (write_halted_lock(dirty_lock_path, "at=start position break: the venue position is not the ledger's", error))
                    logger.log("[GATE] dirty lock written ", dirty_lock_path);
                else
                    logger.log("[GATE] could not write the dirty lock: ", error);
            }
            logger.log("[GATE] refusing to quote: the at=start position check failed (see the [RECON] position line)");
            throw std::runtime_error("at=start position break: a live seat may not quote with a position its ledger does not hold");
        }
    }
    session.build_pipeline();
    // The live pump runs for the whole session, not only around the close-out: the kill switch's own exit goes through
    // `send_close_order`, and without the pump that call takes the replay branch (a plain limit IOC, no drain and no
    // wait), so a tripped seat stays Standby with its position still on the account (2026-12-11 audit).
    if (live_driver.enabled())
        session.pipeline().set_venue_pump([&live_driver] { live_driver.drain(); });
    // The live order-id seed (2026-12-10): the venue's clOrdId is this engine's order id and a live process starts its
    // sequence at 1, so a restart re-issues ids the venue may still hold -- refused as `51016 client order id already
    // exists` (4 in the first 20 minutes after the 2026-12-10 restart). The wall-clock seed is unique per start; a
    // replay keeps 1..N, so every recorded run is unchanged.
    if (live_driver.enabled())
    {
        const auto epoch_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::system_clock::now().time_since_epoch())
                                  .count();
        session.pipeline().set_next_order_id(live_order_id_seed(epoch_ms));
    }
    // The venue's answers carry no timestamp; a recorded order leg is released on the run's own market clock.
    if (live_driver.enabled()) live_driver.attach_pipeline(session.pipeline());
    session.configure([this](Pipeline& pipeline) { apply_pipeline_limits(pipeline); });

    // The websocket feed outlives the L2 feed built over its reader, so it is opened before the feed.
    if (live) live_driver.start_market_feed();
    // The fifth positional argument has always been a delay in milliseconds; a non-zero value now means "pace this
    // replay" and the speed stays at real time, while --live-pacing is the explicit form. A live session is paced by
    // the venue, not by a schedule read from a file.
    const ReplayPacing pacing = replay.pacing();
    // A recording of the delivered stream, when the run asked for one. It is owned by the recorder rather than by
    // the callback because its lifetime is the run's: the two files are opened once, and what they hold is what the
    // feed delivered.
    recorder.open_market_recording();
    // The graceful stop, on the thread that can see the venue: stop new orders, cancel what it still holds, and end
    // the session once it answers zero.
    CloseOutController close_out(cfg_, logger, session.pipeline(), session.portfolio(), &live_driver, recorder,
                                 live_driver.enabled());
    session.start_heartbeat();
    session.set_close_out(close_out);
    install_reload_signal();
    session.run(replay, pacing);

    // The session's end, before the final mark: closing the position is what makes the [PNL] below a realized
    // result rather than a mark, and pricing the exit is the only way to say what the mark was optimistic by.
    if (close_out_on_stop_requested(cfg_, live_driver.enabled())) close_out.close_out(true);
    close_out.final_mark(session.final_mid());
    const MarketDataValidationSummary& validation = session.validation_summary();
    logger.log("[L2 DATA] events=", validation.events, " trades=", validation.trades,
               " depth_snapshots=", validation.depth_snapshots,
               " incremental_batches=", validation.incremental_batches,
               " incremental_snapshot_batches=", validation.incremental_snapshot_batches,
               crossed_book_suffix(l2_book), trade_reference_suffix(session.pipeline().trade_reference()));
    // The reduction slice's last period closes here, after the final mark and before the line it prints on: a position
    // still above the boundary when the feed stopped contributes its time and its PnL rather than vanishing.
    close_out.finalize_inventory_cap();
    session.log_summary();
    if (calib_oracle.enabled())
    {
        const auto last = strategy->calib_last_probability();
        logger.log("[CALIB] decisions=", strategy->calib_decisions(), " last_p=", last ? *last : 0.0);
    }
    close_out.settle_residual();
    session.log_exposure();
    session.write_session_snapshot();
    session.log_gateway_broker();
    live_driver.log_end_recon(session.portfolio(), session.final_mid());
    // Only a clean end (the venue and the ledger both flat and agreeing) removes the dirty lock; anything else keeps it
    // for the operator, and the next window's liquidity gate reads it.
    if (live && !dirty_lock_path.empty())
    {
        if (live_driver.end_position_clean())
        {
            std::string lock_error;
            if (::clear_halted_lock(dirty_lock_path, lock_error)) logger.log("[GATE] dirty lock cleared (clean end recon)");
            else logger.log("[GATE] could not clear the dirty lock: ", lock_error);
        }
        else
        {
            const PortfolioPosition* end_held = session.portfolio().find_position(cfg_.symbol);
            const bool carried = end_held != nullptr && end_held->quantity != 0;
            if (carried)
                logger.log("[GATE] dirty lock kept: the position is carried (", end_held->quantity,
                           " units); verify the venue and run --ops unlock before the next start");
            else
                logger.log("[GATE] dirty lock kept: the at=end position check is not clean");
        }
    }
    recorder.flush_orders_and_log(logger);
    session.log_profiler_report();
    live_driver.stop_market_feed_and_log();
    // A live session whose market feed ended without a stop request, a deadline or a close frame is a dead session:
    // exit non-zero so `Restart=on-failure` re-arms the seat (StartLimitBurst=5 bounds the retries). A clean stop, the
    // --live-seconds deadline and every replay exit 0 as before.
    if (live && live_driver.feed_ended_unexpectedly())
    {
        logger.log("[GATE] the market feed ended unexpectedly; exiting non-zero so systemd re-arms the seat");
        return 1;
    }
    return 0;
}

void Application::run_multi_book_mode() const
{
    // Two instruments, one account. Everything the single-book path builds for itself is built once per symbol
    // -- the book, the decision layer, the venue, the pipeline -- because a pipeline is one engine and one
    // strategy by construction. What is shared is the account, the output files and the delivery path, and the
    // number that only exists at the two-book level is the exposure, which is why it is read here and not by
    // either pipeline.
    Logger logger = make_logger();
    log_venue_tick(logger, cfg_.symbol);
    struct BookSource
    {
        std::string symbol;
        std::string trades_file;
        std::string depth_file;
    };
    const std::array<BookSource, 2> sources{{
        {cfg_.symbol, to_abs_path(cfg_.path_or_port), to_abs_path(cfg_.quotes_path)},
        {cfg_.symbol_b, to_abs_path(cfg_.trades_b_path), to_abs_path(cfg_.depth_b_path)},
    }};

    // Per-stage timing is opt-in here exactly as it is there. The two-book path still refuses it with `--feed-thread`,
    // because one profiler would be written from three places -- two pipelines and a feed -- and the split the
    // single-book path does (one instance per thread) would need one per pipeline as well. A refusal with that reason
    // is honest; a report that merged them would not be.
    StageProfiler stage_profiler(cfg_.profile_sample_interval > 0 ? cfg_.profile_sample_interval
                                                                : StageProfiler::kDefaultSampleInterval);
    StageProfiler* const profiler = cfg_.profile_sample_interval > 0 ? &stage_profiler : nullptr;
    if (cfg_.feed_thread && profiler != nullptr)
        throw std::invalid_argument(
            "--profile-stages with --feed-thread is not supported on the two-book path: the profiler would be "
            "written by two pipelines and the feed, and its report would be a race rather than a measurement");

    // The account is built with the first book's valuation and then told about both, because the two are not
    // interchangeable: a BTC perpetual has a ten dollar face value and an ETH perpetual a one dollar face, and
    // an account holding both with one face value prices the other leg ten times too large.
    const InstrumentSpec first_instrument = instrument_for(sources[0].symbol);
    Portfolio portfolio(first_instrument.quantity_scale, cfg_.starting_cash_usd,
                        first_instrument.unit_notional_usd, first_instrument.multiplier);
    portfolio.set_instrument(first_instrument);

    const std::string source = "deribit;symbols=" + sources[0].symbol + "," + sources[1].symbol +
                               ";trades=" + sources[0].trades_file + "," + sources[1].trades_file +
                               ";depth=" + sources[0].depth_file + "," + sources[1].depth_file;
    auto output_files = open_output_files(source, "source_l2_market_data");

    MultiBook books(portfolio);
    books.set_profiler(profiler);
    std::vector<std::unique_ptr<IMarketEventReader>> streams;
    // The legs are built in three passes rather than one, because a resumed session has to resolve each book's
    // inherited orders at that book's own venue *before* a pipeline exists: a cancel that arrived at a pipeline
    // would be an orphan report from a client that has not started trading.
    std::vector<std::unique_ptr<BookLeg>> legs;
    std::unordered_map<std::string, IMatchingEngine*> venues;
    for (const BookSource& book_source : sources)
    {
        // The leg is heap-allocated and never moved: the strategy and the venue are built with the address of
        // its instrument, so that address is part of the leg's contract rather than an accident of iteration.
        auto leg = std::make_unique<BookLeg>();
        leg->instrument = instrument_for(book_source.symbol);
        portfolio.set_instrument(leg->instrument);
        leg->book = std::make_unique<L2OrderBook>(leg->instrument.tick_size);
        leg->strategy = make_strategy(cfg_.strategy_name, strategy_config(leg->instrument));
        leg->strategy->set_max_exposure_usd(cfg_.max_exposure_usd);
        leg->venue = std::make_unique<MatchingEngine>(leg->instrument.tick_size,
                                                      fee_schedule_of(leg->instrument),
                                                      engine_config(leg->instrument));
        venues[leg->instrument.symbol] = leg->venue.get();
        legs.push_back(std::move(leg));
    }

    // The account comes back once and each book's orders are resolved at its own venue, before anything quotes.
    std::optional<SessionSnapshot> resumed;
    if (!cfg_.snapshot_in_path.empty())
    {
        SessionSnapshot snapshot;
        std::string snapshot_error;
        if (!read_snapshot(to_abs_path(cfg_.snapshot_in_path), snapshot, snapshot_error))
            throw std::invalid_argument(snapshot_error);
        for (const ResumeSummary& summary : resume_session(snapshot, portfolio, venues))
        {
            logger.log("[RESUME] ", summary.to_log_string());
            // The same refusal as the single-book path, and for the same reason: each leg's orders are resolved at its own
            // venue, and an order one of them did not answer about is a position nobody has looked at.
            if (summary.orders_unknown != 0)
                throw std::runtime_error(
                    "the venue did not answer about " + std::to_string(summary.orders_unknown) + " order(s) of " +
                    summary.symbol +
                    "; refusing to start on top of them -- check the account with tools/live/okx_probe.py and run again");
        }
        resumed = std::move(snapshot);
    }

    for (std::size_t index = 0; index < legs.size(); ++index)
    {
        BookLeg& leg = *legs[index];
        const BookSource& book_source = sources[index];
        leg.pipeline = std::make_unique<Pipeline>(output_files.orders, output_files.trades,
                                                  *leg.strategy, *leg.venue, portfolio,
                                                  leg.instrument.tick_size);
        // The prints are scored against each book's own midpoint, which is the only reference a depth run has. The
        // limits are the defaults here because they are the defaults on this path's feed as well: the only field of
        // the validation config this path changes is the reader-boundary one, which the trade check does not read.
        leg.pipeline->set_trade_reference_limits(MarketDataValidationConfig{});
        // The same settings the single-book path applies, applied to the book they belong to. The exposure
        // ceiling is in dollars and lives on the pipeline, so each book measures its own exposure against the
        // same cash rather than the two together measuring against it.
        leg.pipeline->set_collateral(cfg_.starting_cash_usd, leg.instrument.unit_notional_usd,
                                     leg.instrument.quantity_scale, leg.instrument.multiplier);
        leg.pipeline->set_close_out_cross_bps(cfg_.close_out_cross_bps);
        leg.pipeline->set_flatten_reduce_only(cfg_.flatten_reduce_only);
        leg.pipeline->set_inv_above_limit(cfg_.inventory_limit_override, cfg_.inv_above_frac);
        leg.pipeline->set_profiler(profiler);
        apply_pipeline_limits(*leg.pipeline);
        leg.pipeline->set_schedule_terms(leg.instrument.fee_per_share,
                                         leg.instrument.min_commission_per_order);
        leg.pipeline->set_markout_cover(cfg_.markout_cover);
        leg.pipeline->set_gate_diagnostics(cfg_.markout_cover || cfg_.flatten_band > 0);
        leg.pipeline->set_markout_horizon(cfg_.markout_horizon);
        // The hard exposure cap is the account's, not each book's: without this, two books would each compare
        // their own notional with the same cash and both would report no violation while the account held twice
        // the cap. The provider hands over every book's last midpoint, and the pipeline values the account with
        // its own symbol left out.
        leg.pipeline->set_account_marks([&books] { return books.marks(); });
        if (resumed)
        {
            const auto book = std::find_if(resumed->books.begin(), resumed->books.end(),
                                           [&leg](const SessionBook& candidate)
                                           { return candidate.symbol == leg.instrument.symbol; });
            if (book == resumed->books.end())
                throw std::invalid_argument("session snapshot does not name " + leg.instrument.symbol);
            leg.pipeline->set_next_order_id(book->next_order_id);
            leg.pipeline->hold_submissions_until(book->last_ts);
        }

        // A venue brings either its own trade archive and a JSON Lines book, or the CSV pair this repository
        // started with, and the depth file says which. It is decided per leg, because two books need not come
        // from the same venue.
        const std::string format = market_data_format_of(book_source.depth_file);
        if (format == "okx")
        {
            streams.push_back(make_okx_trade_reader(book_source.trades_file, leg.instrument.symbol,
                                                    leg.instrument.contract_size,
                                                    leg.instrument.quantity_scale));
            streams.push_back(make_okx_book_reader(book_source.depth_file, leg.instrument.symbol,
                                                   leg.instrument.contract_size,
                                                   leg.instrument.quantity_scale));
        }
        else
        {
            streams.push_back(make_deribit_trade_reader(book_source.trades_file));
            streams.push_back(make_deribit_depth_reader(book_source.depth_file));
        }
        books.add_leg(std::move(legs[index]));
    }

    logger.log("[Mode: L2 Replay] symbols=", sources[0].symbol, ",", sources[1].symbol,
               " trades=", sources[0].trades_file, ",", sources[1].trades_file,
               " depth=", sources[0].depth_file, ",", sources[1].depth_file,
               " strategy=", cfg_.strategy_name,
               " queue_model=", queue_model_name(cfg_.queue_model), " books=", books.legs().size(),
               " maker_fee_rate=", first_instrument.maker_fee_rate,
               " min_commission_per_order=", first_instrument.min_commission_per_order);

    const ReplayPacing pacing{.enabled = cfg_.live_pacing || cfg_.delay > 0,
                              .speed = cfg_.live_pacing ? cfg_.live_pacing_speed : 1.0};
    MarketDataValidationConfig validation_config;
    validation_config.validate_incremental_update_fields = !cfg_.fast_validation;
    validation_config.use_abs_trade_deviation = binary_outcome_exchange(first_instrument.exchange);
    validation_config.trade_price_tick = first_instrument.tick_size;
    // The books' readers as one ordered stream: the merge the feed already performs for one instrument's
    // trades and depth, one level up. The feed below takes it already merged, so nothing in the delivery path
    // needed a second merge loop, and the merge itself is testable with no feed at all.
    auto merged = std::make_unique<MergedMarketEventReader>(std::move(streams));
    const auto consume = [&books](const MarketEvent& event) { books.process(event); };
    std::unique_ptr<L2ReplayFeed> feed;
    std::unique_ptr<ThreadedReplayFeed> threaded_feed;
    const std::size_t hand_off_capacity =
        cfg_.ring_capacity == 0 ? ThreadedReplayFeed::kDefaultRingCapacity : cfg_.ring_capacity;
    if (cfg_.feed_thread)
        threaded_feed = std::make_unique<ThreadedReplayFeed>(std::move(merged), consume, pacing,
                                                             validation_config, hand_off_capacity);
    else
        feed = std::make_unique<L2ReplayFeed>(std::move(merged), consume, pacing, validation_config);
    if (threaded_feed)
    {
        threaded_feed->set_profiler(profiler);
        threaded_feed->run();
    }
    else
    {
        feed->set_profiler(profiler);
        feed->run();
    }
    const PacingSummary& pacing_summary =
        threaded_feed ? threaded_feed->pacing_summary() : feed->pacing_summary();
    const MarketDataValidationSummary& validation =
        threaded_feed ? threaded_feed->validation_summary() : feed->validation_summary();

    // The same rule per book: a leg that was given no market events is a book whose file named the wrong symbol, and
    // the run would otherwise report it as a book that simply never traded. The merged stream's own count cannot show
    // this, because it says how many events arrived in total rather than how many reached each book.
    for (const auto& leg : books.legs())
        if (leg->events == 0)
            throw std::runtime_error("book " + leg->instrument.symbol + " was given no market events");
    if (pacing.enabled) logger.log("[LIVE] ", pacing_summary.to_log_string());
    if (threaded_feed)
        logger.log("[LATENCY] ", threaded_feed->latency_summary().to_log_string());
    // The session's end, before the final mark: each book is closed at its own touch, and the account's [PNL] below
    // is then a realized result rather than a mark. A book that was already flat prints nothing.
    if (cfg_.close_out)
    {
        for (const WindDownSummary& wind_down : books.close_out())
            logger.log("[WIND-DOWN] ", wind_down.to_log_string());
    }
    // The account's final mark at every leg's last midpoint, in one call: a leg whose book never showed a
    // two-sided quote is absent from the map and keeps the value the last mark gave it.
    portfolio.mark_to_market(books.marks());
    // Each leg's last period closes here, on the same rule the single-book path uses: after the final mark, before the
    // line it prints on.
    for (const auto& leg : books.legs()) leg->pipeline->finalize_inventory_cap();
    logger.log("[L2 DATA] events=", validation.events, " trades=", validation.trades,
               " depth_snapshots=", validation.depth_snapshots,
               " incremental_batches=", validation.incremental_batches,
               " incremental_snapshot_batches=", validation.incremental_snapshot_batches,
               " books=", books.legs().size(), crossed_book_suffix(books),
               trade_reference_suffix(books));
    // One [EXECUTION] block per book, with the symbol on the line because the tag alone no longer says which
    // book it describes, then the account once. [PNL] is deliberately absent: its per-fill columns divide the
    // account's money by one book's fill count, which is one book's denominator for the whole account's result.
    // Every number it would carry is either in [PORTFOLIO] or in the book's own [EXECUTION] line.
    for (const auto& leg : books.legs())
    {
        logger.log(leg->pipeline->summary().to_log_string(leg->instrument.symbol,
                                                          /*include_account=*/false));
        logger.log("[BOOK] symbol=", leg->instrument.symbol, " events=", leg->events);
    }
    std::string account = books.legs().front()->pipeline->summary().portfolio_to_log_string();
    if (!account.empty() && account.front() == '\n') account.erase(account.begin());
    logger.log(account);
    logger.log("[EXPOSURE] ", books.exposure().to_log_string());
    // The session as this run leaves it, for a process that has to take over: one account and one record per book,
    // each with its own clock, id sequence and working orders. Written last, after the final mark, so the snapshot
    // and the lines above describe the same moment.
    if (!cfg_.snapshot_out_path.empty())
    {
        const SessionSnapshot snapshot = capture_session(books, portfolio);
        std::string snapshot_error;
        if (!write_snapshot(to_abs_path(cfg_.snapshot_out_path), snapshot, snapshot_error))
            throw std::invalid_argument(snapshot_error);
        uint64_t working = 0;
        for (const SessionBook& book : snapshot.books) working += book.working_orders.size();
        logger.log("[SNAPSHOT] path=", to_abs_path(cfg_.snapshot_out_path),
                   " books=", snapshot.books.size(), " orders=", working,
                   " legs=", snapshot.account.positions.size(), " cash_usd=", snapshot.account.cash);
    }
    if (profiler != nullptr) std::cout << profiler->report() << std::flush;
}

void Application::run_legacy_udp_mode() const
{
    int port = std::stoi(cfg_.path_or_port);
    Logger logger = make_logger();
    logger.log("[Mode: Legacy UDP] Listening on UDP port: ", port,
               "... strategy=", cfg_.strategy_name);

    auto output_files = open_output_files("udp://" + std::to_string(port));
    OrderBook order_book;
    auto strategy = make_strategy(cfg_.strategy_name);
    MatchingEngine engine;
    Portfolio portfolio;
    Pipeline pipeline(output_files.orders, output_files.trades, *strategy, engine, portfolio);
    legacy::TickPipeline tick_pipeline(pipeline, order_book, order_book, engine);
    pipeline.set_collateral(cfg_.starting_cash_usd, 0.0);
    apply_pipeline_limits(pipeline);
    UdpFeed feed(port);
    feed.start();

    legacy::Tick tick;
    while (true)
    {
        if (feed.pop_tick(tick))
        {
            tick_pipeline.process(tick);
        }
        else
        {
            _mm_pause();
        }
    }
}
