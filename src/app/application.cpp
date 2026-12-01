#include "app/application.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <immintrin.h>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "lines/carry_ledger.h"
#include "accounting/portfolio.h"
#include "lines/live_venue.h"
#include "lines/tcp_venue_transport.h"
#include "lines/reconciliation.h"
#include "app/multi_book.h"
#include "app/pipeline.h"
#include "app/session_state.h"
#include "app/strategy_factory.h"
#include "common/instrument_spec.h"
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

Application::Application(const AppConfig& cfg) : cfg_(cfg) {}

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
    return instrument;
}

StrategyFactoryConfig Application::strategy_config(const InstrumentSpec& instrument) const
{
    return StrategyFactoryConfig{
        .instrument = &instrument,
        .order_size_override = cfg_.order_size_override,
        .inventory_limit_override = cfg_.inventory_limit_override,
        .skew_limit = cfg_.skew_limit,
        .reduce_only_exit = cfg_.reduce_only_exit,
        .base_spread_ticks_override = cfg_.base_spread_ticks,
        .base_spread_bps = cfg_.base_spread_bps,
        .onesided_inventory_frac = cfg_.onesided_inventory_frac,
        .throttle_adverse_bps = cfg_.throttle_adverse_bps,
        .throttle_units = cfg_.throttle_units,
        .layer_step_bps = cfg_.layer_step_bps,
        .amend_instead_of_cancel = cfg_.amend_instead_of_cancel,
        .amend_deadband_ticks = cfg_.amend_deadband_ticks,
        .amend_on_toxicity = cfg_.amend_on_toxicity,
        .toxicity_imbalance = cfg_.toxicity_imbalance,
        .wind_down_skew_minutes = cfg_.wind_down_skew_minutes,
        .wind_down_end_minute = cfg_.wind_down_end_minute,
        .wind_down_skew_ticks = cfg_.wind_down_skew_ticks,
        .wind_down_adverse_bps = cfg_.wind_down_adverse_bps,
        .as_skew_bps = cfg_.as_skew_bps,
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
        .edge_cover_ticks_override = cfg_.edge_cover_ticks,
        .markout_cover = cfg_.markout_cover,
        .flatten_band_units = cfg_.flatten_band,
        .min_spread_ticks_override = cfg_.min_spread_ticks,
        .jump_window_ms = cfg_.jump_window_ms,
        .jump_ticks = cfg_.jump_ticks,
        .jump_cooldown_ms = cfg_.jump_cooldown_ms,
        .advance_debounce_ms = cfg_.advance_debounce_ms,
        .close_side_ticks_override = cfg_.close_side_ticks,
        .extra_layers = cfg_.extra_layers,
        .trend = cfg_.trend,
        .trend_entry = cfg_.trend_entry,
        .execution = StrategyFactoryConfig::ExecutionParams{
            .side = cfg_.parent_side,
            .quantity = cfg_.parent_quantity,
            .horizon_us = cfg_.parent_horizon_us,
            .algo = execution_algo_of(cfg_.algo),
            .slices = cfg_.algo_slices,
            .participation = cfg_.algo_participation,
            .post_first = cfg_.algo_entry == "post",
            .post_timeout_us = cfg_.algo_post_timeout_seconds * 1'000'000}};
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
            run_l2_session_mode();
            return 0;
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
    // The positional scale overrides the venue's own lot step; without one, the step is what makes a unit mean
    // the same thing on every symbol.
    if (cfg_.has_quantity_scale) instrument.quantity_scale = cfg_.quantity_scale;
    // The venue's fee schedule unless a run asks for a different one. The override exists for the fee
    // question, so it is echoed in the mode line rather than left for a reader to infer from the numbers.
    if (cfg_.has_maker_fee_rate) instrument.maker_fee_rate = cfg_.maker_fee_rate;
    const std::string trades_file = to_abs_path(cfg_.path_or_port);
    const std::string quotes_file = to_abs_path(cfg_.quotes_path);
    Logger logger = make_logger();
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
    auto strategy = make_strategy(cfg_.strategy_name,
                                  StrategyFactoryConfig{
                                      .instrument = &instrument,
                                      .order_size_override = cfg_.order_size_override,
                                      .inventory_limit_override = cfg_.inventory_limit_override,
                                      .base_spread_ticks_override = cfg_.base_spread_ticks,
                                      .base_spread_bps = cfg_.base_spread_bps,
                                      .onesided_inventory_frac = cfg_.onesided_inventory_frac,
        .throttle_adverse_bps = cfg_.throttle_adverse_bps,
        .throttle_units = cfg_.throttle_units,
                                      .layer_step_bps = cfg_.layer_step_bps,
                                      .amend_instead_of_cancel = cfg_.amend_instead_of_cancel,
                                      .amend_deadband_ticks = cfg_.amend_deadband_ticks,
                                      .amend_on_toxicity = cfg_.amend_on_toxicity,
                                      .toxicity_imbalance = cfg_.toxicity_imbalance,
                                      .wind_down_skew_minutes = cfg_.wind_down_skew_minutes,
                                      .wind_down_end_minute = cfg_.wind_down_end_minute,
                                      .wind_down_skew_ticks = cfg_.wind_down_skew_ticks,
                                      .wind_down_adverse_bps = cfg_.wind_down_adverse_bps,
                                      .as_skew_bps = cfg_.as_skew_bps,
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
                                      .refresh_price_ticks_override =
                                          cfg_.refresh_price_ticks_override,
                                      .edge_cover_ticks_override = cfg_.edge_cover_ticks,
                                      .min_spread_ticks_override = cfg_.min_spread_ticks,
                                      .jump_window_ms = cfg_.jump_window_ms,
                                      .jump_ticks = cfg_.jump_ticks,
                                      .jump_cooldown_ms = cfg_.jump_cooldown_ms,
                                      .advance_debounce_ms = cfg_.advance_debounce_ms,
                                      .close_side_ticks_override = cfg_.close_side_ticks,
                                      .extra_layers = cfg_.extra_layers,
                                      .trend = cfg_.trend,
                                      .trend_entry = cfg_.trend_entry,
                                      .execution = StrategyFactoryConfig::ExecutionParams{
                                          .side = cfg_.parent_side,
                                          .quantity = cfg_.parent_quantity,
                                          // This path's clock is milliseconds, so the deadline and the post
                                          // timeout are converted here rather than in the strategy.
                                          .horizon_us = cfg_.parent_horizon_us / 1'000,
                                          .algo = execution_algo_of(cfg_.algo),
                                          .slices = cfg_.algo_slices,
                                          .participation = cfg_.algo_participation,
                                          .post_first = cfg_.algo_entry == "post",
                                          .post_timeout_us = cfg_.algo_post_timeout_seconds * 1'000}});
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

void Application::run_l2_session_mode() const
{
    // A live session and a file replay differ only in where their readers come from, so one method
    // owns both: `live` selects the websocket for the market events, and every choice below that is
    // not about the source is shared. The file path needs its two inputs up front; the live one opens
    // its socket further down, beside the file readers it stands in for.
    const bool live = cfg_.mode == AppMode::WebSocket;
    std::string trades_file;
    std::string depth_file;
    std::string format;
    bool okx = false;
    if (!live)
    {
        trades_file = to_abs_path(cfg_.path_or_port);
        depth_file = to_abs_path(cfg_.quotes_path);
        // The depth file says which venue it came from, so the format is not a command line argument.
        format = market_data_format_of(depth_file);
        okx = format == "okx";
    }

    // The symbol decides the instrument, through the registry and the two flags that re-price it; see
    // `instrument_for`. A symbol with no entry is an error rather than a default, because a default would
    // quietly price the wrong tick with the wrong fee.
    const InstrumentSpec instrument = instrument_for(cfg_.symbol);
    Logger logger = make_logger();
    if (live)
        logger.log("[Mode: WebSocket] endpoint=", cfg_.ws_host, ":", cfg_.ws_port,
                   " target=", cfg_.ws_target, " symbol=", cfg_.symbol,
                   " strategy=", cfg_.strategy_name,
                   " queue_model=", queue_model_name(cfg_.queue_model),
                   " maker_fee_rate=", instrument.maker_fee_rate,
                   " min_commission_per_order=", instrument.min_commission_per_order,
                   " regulatory_fee_rate=", instrument.regulatory_fee_rate,
                   " clearing_fee_per_share=", instrument.clearing_fee_per_share,
                   " audit_fee_per_share=", instrument.audit_fee_per_share,
                   " maker_rebate_per_share=", instrument.maker_rebate_per_share,
                   " fee_per_share=", instrument.fee_per_share);
    else
        logger.log("[Mode: L2 Replay] trades=", trades_file, " depth=", depth_file,
                   " symbol=", cfg_.symbol, " strategy=", cfg_.strategy_name,
                   " queue_model=", queue_model_name(cfg_.queue_model),
                   " maker_fee_rate=", instrument.maker_fee_rate,
                   " min_commission_per_order=", instrument.min_commission_per_order,
                   " regulatory_fee_rate=", instrument.regulatory_fee_rate,
                   " clearing_fee_per_share=", instrument.clearing_fee_per_share,
                   " audit_fee_per_share=", instrument.audit_fee_per_share,
                   " maker_rebate_per_share=", instrument.maker_rebate_per_share,
                   " fee_per_share=", instrument.fee_per_share);

    // Per-stage timing is opt-in. The profiler allocates nothing until sampling starts, so
    // a run without --profile-stages pays nothing beyond this construction.
    StageProfiler stage_profiler(cfg_.profile_sample_interval > 0
                                     ? cfg_.profile_sample_interval
                                     : StageProfiler::kDefaultSampleInterval);
    // The threaded path brackets two of the eight stages on the feed thread (`read+parse`, `validate`) and the other
    // six on the consumer, so it needs one profiler per thread. A single instance written from both is a race, which
    // is why the combination used to be refused rather than measured -- and refusing it left the ring's own cost
    // unmeasurable, because `[LATENCY]` counts in microseconds and the hand-off is a hundred nanoseconds.
    StageProfiler feed_stage_profiler(cfg_.profile_sample_interval > 0
                                          ? cfg_.profile_sample_interval
                                          : StageProfiler::kDefaultSampleInterval);
    StageProfiler* const profiler = cfg_.profile_sample_interval > 0 ? &stage_profiler : nullptr;
    // On the direct path both sides are one thread, and the feed's `start_event()` already opens the event the
    // consumer fills, so the feed is given the same instance it always was.
    const bool split_profiler = profiler != nullptr && cfg_.feed_thread;
    StageProfiler* const feed_profiler = split_profiler ? &feed_stage_profiler : profiler;

    // The source string names where the runtime files came from, so a live session records its
    // endpoint where a replay records its two files.
    const std::string source =
        live ? std::string("websocket;endpoint=") + cfg_.ws_host + ":" +
                   std::to_string(cfg_.ws_port) + ";symbol=" + cfg_.symbol +
                   ";tick_size=" + std::to_string(instrument.tick_size)
             : format + ";trades=" + trades_file + ";depth=" + depth_file + ";symbol=" + cfg_.symbol +
                   ";tick_size=" + std::to_string(instrument.tick_size);
    auto output_files = open_output_files(source, "source_l2_market_data");
    L2OrderBook l2_book(instrument.tick_size);
    auto strategy = make_strategy(cfg_.strategy_name, strategy_config(instrument));
    MatchingEngine engine(instrument.tick_size, fee_schedule_of(instrument),
                          engine_config(instrument));
    // The live order leg: with --live-orders the venue is the relay's order channel instead of the in-process
    // matcher. The adapter is an `IMatchingEngine` like the other two, so the broker, the recorder and the gateway
    // above it are unchanged -- which is the claim ADR 0005 decision 1 made, and this is the line that cashes it.
    std::unique_ptr<TcpVenueTransport> live_transport;
    std::unique_ptr<LiveVenue> live_venue;
    std::mutex venue_lines_mutex;
    std::vector<std::string> venue_lines;
    if (cfg_.live_orders)
    {
        const auto colon = cfg_.venue_endpoint.rfind(':');
        int port = 0;
        bool shaped = colon != std::string::npos && colon + 1 < cfg_.venue_endpoint.size();
        if (shaped)
        {
            try
            {
                port = std::stoi(cfg_.venue_endpoint.substr(colon + 1));
            }
            catch (const std::exception&)
            {
                shaped = false;
            }
        }
        if (!shaped || port <= 0 || port > 65535)
            throw std::invalid_argument("--venue-endpoint is HOST:PORT and '" + cfg_.venue_endpoint +
                                        "' is not");
        live_transport = std::make_unique<TcpVenueTransport>(cfg_.venue_endpoint.substr(0, colon),
                                                             static_cast<uint16_t>(port));
        // A start that never finishes has to name the step it stopped on: measured 2026-11-29, the NES seat's engine
        // printed `[Mode]` and nothing else for a hundred minutes, and the journal could not say whether it was the
        // transport, the equity query or the market feed that held it -- the unit was stopped with SIGKILL and the
        // end-of-run lines went with it. One line per step costs a line and makes the next hang a named step.
        logger.log("[START] step=venue-transport endpoint=", cfg_.venue_endpoint);
        if (!live_transport->connect())
            throw std::runtime_error("the venue endpoint " + cfg_.venue_endpoint +
                                     " refused the connection: start the relay's order channel first");
        live_venue = std::make_unique<LiveVenue>(
            *live_transport,
            LiveVenueConfig{.max_orders = cfg_.venue_max_orders,
                            .max_order_notional_usd = cfg_.venue_max_notional_usd,
                            .quantity_scale = instrument.quantity_scale,
                            .unit_notional_usd = instrument.unit_notional_usd,
                            .multiplier = instrument.multiplier,
                            .max_orders_per_second = cfg_.venue_orders_per_second});
        // The transport's receive thread only queues a line; the adapter sees it on the consuming thread, so
        // every accounting mutation happens where the replay already mutates it.
        live_transport->set_line_handler(
            [&venue_lines, &venue_lines_mutex](std::string_view line)
            {
                std::lock_guard<std::mutex> guard(venue_lines_mutex);
                venue_lines.emplace_back(line);
            });
    }
    // A recorded order leg as the venue: the same seam as the live adapter, with the answers read from the file
    // `--record-orders` wrote and each one due on the clock it was recorded with. It replaces the in-process
    // matcher, which is the point -- the fills are the session's, not the book's.
    std::unique_ptr<RecordedVenue> recorded_venue;
    if (!cfg_.order_replay_path.empty())
        recorded_venue = std::make_unique<RecordedVenue>(to_abs_path(cfg_.order_replay_path) + "_orders.csv");
    IMatchingEngine* inner = &engine;
    if (live_venue) inner = live_venue.get();
    else if (recorded_venue) inner = recorded_venue.get();
    // The paper broker wraps the venue rather than replacing it: the strategy, the book and the
    // accounting do not know it is there, and with no faults configured it forwards every call and every
    // report, which is what makes a run with it comparable to one without.
    std::unique_ptr<PaperBroker> broker;
    if (cfg_.paper_broker)
    {
        broker = std::make_unique<PaperBroker>(
            *inner, BrokerFaults{.reject_every = cfg_.broker_reject_every,
                                 .partial_every = cfg_.broker_partial_every,
                                 .drop_every = cfg_.broker_drop_every,
                                 .outage_after = cfg_.broker_outage_after,
                                 .outage_holds = cfg_.broker_outage_holds});
    }
    IMatchingEngine* venue = broker ? static_cast<IMatchingEngine*>(broker.get()) : inner;
    // The live leg's replies are applied here, on the consuming thread, at the point the run is about to look at
    // the market: a fill that arrived between two events is seen before the next decision and never from the
    // transport's own thread.
    const auto drain_venue = [&]() -> std::size_t
    {
        if (!live_venue) return 0;
        std::vector<std::string> lines;
        {
            std::lock_guard<std::mutex> guard(venue_lines_mutex);
            lines.swap(venue_lines);
        }
        for (const std::string& line : lines) live_venue->on_frame(line);
        return lines.size();
    };
    // The queries' answers share the socket with the reports, and a query can be asked before the pipeline exists (a
    // resume) or while a caller is inside its own walk (the gateway's timeout sweep). So the pump applies the three
    // query frames and leaves everything else queued, in order, for the drain the pipeline already performs: a fill
    // delivered at a query would otherwise be applied with no callback to book it.
    const auto drain_query_answers = [&]()
    {
        std::vector<std::string> lines;
        {
            std::lock_guard<std::mutex> guard(venue_lines_mutex);
            lines.swap(venue_lines);
        }
        std::vector<std::string> reports;
        for (const std::string& line : lines)
        {
            const bool answer = line.rfind("PENDING", 0) == 0 || line.rfind("EQUITY", 0) == 0 ||
                                line.rfind("POSITION", 0) == 0;
            if (answer) live_venue->on_frame(line);
            else reports.push_back(line);
        }
        if (!reports.empty())
        {
            // Put them back at the front, because they arrived before whatever the reader queued meanwhile.
            std::lock_guard<std::mutex> guard(venue_lines_mutex);
            reports.insert(reports.end(), venue_lines.begin(), venue_lines.end());
            venue_lines.swap(reports);
        }
    };
    if (live_venue) live_venue->set_query_pump([&drain_query_answers] { drain_query_answers(); });
    // The order leg's recording, innermost of the decorators on purpose: it records what the venue itself was
    // asked and what the venue itself answered. Outside the gateway it would record a retry as an order the venue
    // never received, and outside the broker it would miss the refusals the broker invents. Off unless asked for,
    // which is what every recorded run in the documents is.
    std::unique_ptr<RecordingEngine> order_log;
    if (!cfg_.order_log_path.empty())
    {
        order_log = std::make_unique<RecordingEngine>(*venue, to_abs_path(cfg_.order_log_path));
        venue = order_log.get();
    }
    // The gateway is the client's side of the order path, so it sits outside the broker: what it absorbs,
    // times out or re-sends is decided before the broker or the venue sees anything. With every knob at
    // zero it forwards every call and every report, and the run is the run without it.
    std::unique_ptr<OrderGateway> gateway;
    if (cfg_.order_gateway)
    {
        gateway = std::make_unique<OrderGateway>(
            *venue, GatewayConfig{.ack_timeout_us = cfg_.gateway_ack_timeout_us,
                                  .retry_on_timeout = cfg_.gateway_retry_on_timeout});
        venue = gateway.get();
    }
    // The cash the ledger opens with. `--starting-cash=venue` asks the account instead of the operator: an account its
    // own tests trade has a balance that moves, and this number is the exposure ceiling and the kill switch's baseline,
    // not only the opening balance -- so a figure copied into a live file is a risk limit for an account that no longer
    // exists. A venue that does not answer is a run that would open on a guess, so it refuses rather than defaulting.
    double starting_cash_usd = cfg_.starting_cash_usd;
    if (cfg_.starting_cash_from_venue)
    {
        if (!live_venue)
            throw std::invalid_argument(
                "--starting-cash=venue needs a live venue: a replay has no account to ask (pass the figure, or run "
                "with --live-orders and the relay's order channel)");
        logger.log("[START] step=equity-query (the venue's USDT equity, which the ledger opens on)");
        if (!live_venue->refresh_equity() || !live_venue->venue_equity_usd().has_value())
            throw std::runtime_error(
                "--starting-cash=venue: the venue did not answer the equity query; refusing to open the ledger on a "
                "guess (the operator's file is /etc/toyquant/live.env, and `tools/live/okx_probe.py equity` is the "
                "same question)");
        starting_cash_usd = *live_venue->venue_equity_usd();
        if (!(starting_cash_usd > 0.0))
            throw std::runtime_error("--starting-cash=venue: the venue reports an equity of " +
                                     std::to_string(starting_cash_usd) + ", which is not a balance to open on");
        // Said out loud, because the at-start line below is now a comparison of the venue with itself: the accounting
        // check is the at-end line, and a reader who did not know that would read `ok` as a measurement it is not.
        logger.log("[RECON] baseline starting_cash_usd=", starting_cash_usd,
                   " source=venue-adopted at=start (the at=start comparison below is therefore a tautology; "
                   "at=end is the accounting check)");
    }
    Portfolio portfolio(instrument.quantity_scale, starting_cash_usd, instrument.unit_notional_usd,
                        instrument.multiplier);
    // A resumed session puts the account back where the previous process left it and resolves every order that
    // snapshot listed against the venue, before this process quotes anything. The venue is asked rather than
    // believed: an order that filled while nobody was listening is exactly the state a snapshot cannot describe.
    std::optional<SessionSnapshot> resumed;
    if (!cfg_.snapshot_in_path.empty())
    {
        SessionSnapshot snapshot;
        std::string snapshot_error;
        if (!read_snapshot(to_abs_path(cfg_.snapshot_in_path), snapshot, snapshot_error))
            throw std::invalid_argument(snapshot_error);
        if (snapshot.books.size() != 1 || snapshot.books.front().symbol != instrument.symbol)
        {
            throw std::invalid_argument("session snapshot is for " +
                                        (snapshot.books.empty() ? std::string("no book")
                                                                : snapshot.books.front().symbol) +
                                        ", not " + instrument.symbol);
        }
        // A live resume asks the venue which orders it still holds before it resolves one, and refuses to start if
        // the venue will not answer: a recovery that assumed "none working" would leave every inherited order alive.
        if (live_venue && !live_venue->refresh_pending())
            throw std::runtime_error(
                "--snapshot-in against a live venue needs the venue's pending-orders query: run the relay's order "
                "leg with --order-rest (a simulated venue has no list to ask)");
        for (const ResumeSummary& summary : resume_session(snapshot, portfolio, {{instrument.symbol, venue}}))
        {
            logger.log("[RESUME] ", summary.to_log_string());
            // Fail closed: an order the venue did not answer about is an order nobody has looked at, and a session that
            // starts on top of one is managing a position it cannot see. Refusing here is cheaper than any recovery --
            // the operator runs `tools/live/okx_probe.py all`, takes the account back to flat or confirms it, and starts
            // again. Measured 2026-11-21: a relay that answered `PENDING unavailable` used to count every inherited
            // order as gone, which is the same session starting blind.
            if (summary.orders_unknown != 0)
                throw std::runtime_error(
                    "the venue did not answer about " + std::to_string(summary.orders_unknown) + " order(s) of " +
                    summary.symbol +
                    "; refusing to start on top of them -- check the account with tools/live/okx_probe.py and run again");
        }
        resumed = std::move(snapshot);
    }
    // The venue's account against the ledger's opening balance, before anything is quoted. A fresh run opens at
    // `--starting-cash`; a resumed one opens at the snapshot, marked at the prices it recorded. Printing this at the
    // start rather than only at the end is the difference between a run that reports a wrong base after an hour and
    // one that says so in its first second.
    if (resumed && !resumed->marks.empty()) portfolio.mark_to_market(resumed->marks);
    // The unit each side counts a quantity in, built once and used by both position lines below: the ledger's from the
    // run's instrument, the venue's from the relay's own answer. A line that stated it separately could state it
    // differently, which is the disagreement the two statements exist to catch -- so the pair is made here rather than
    // twice. It is called only inside the `if (live_venue)` blocks, which is what makes the capture safe.
    const auto position_units = [&]
    {
        return std::pair<PositionUnits, PositionUnits>(
            PositionUnits{live_venue->venue_units_per_coin(), live_venue->venue_coin()},
            PositionUnits{static_cast<std::int64_t>(instrument.quantity_scale), base_coin_of(instrument.symbol)});
    };
    if (live_venue)
    {
        const bool answered = live_venue->refresh_equity();
        const std::optional<double> venue_equity =
            answered ? live_venue->venue_equity_usd() : std::nullopt;
        // The quantity half of the same question, at the same moment. A resumed session puts positions back from a
        // file, and the venue is the only one that can say whether those are still the positions it holds.
        const std::optional<std::int64_t> venue_position =
            live_venue->refresh_position() ? live_venue->venue_position() : std::nullopt;
        const PortfolioMetrics opening = portfolio.metrics();
        std::optional<double> ledger_equity;
        if (opening.marks_complete) ledger_equity = opening.equity;
        const double reference = ledger_equity.value_or(starting_cash_usd);
        // One basis point of the account with a cent floor: a venue mark and the run's midpoint differ by about a
        // basis point of the position, while a missing fee is around a basis point of a small account -- so this is
        // the width at which a real accounting break is not hidden by the mark. Ten basis points was tried first and
        // a 64 to 76 USD gap on an 80k demo account read `ok`.
        const double tolerance = std::max(0.05, 0.0001 * std::abs(reference));
        logger.log("[RECON] at=start ",
                   reconcile_equity(venue_equity, ledger_equity, tolerance).to_log_string());
        const auto* opening_held = portfolio.find_position(cfg_.symbol);
        const std::optional<std::int64_t> opening_position =
            opening_held != nullptr ? std::optional<std::int64_t>(opening_held->quantity)
                                    : std::optional<std::int64_t>(0);
        // What each number is counted in, stated from both sides by the one place that names it.
        const auto [venue_unit, ledger_unit] = position_units();
        logger.log("[RECON] at=start position ",
                   reconcile_position(venue_position, opening_position, 0, venue_unit, ledger_unit)
                       .to_log_string());
    }
    Pipeline pipeline(output_files.orders, output_files.trades, *strategy, *venue, portfolio,
                      instrument.tick_size);
    // A live venue's answers carry no timestamp, and a recorded order leg is released on one: stamped here
    // with the run's own market clock, one microsecond before the event this run is about to apply it at.
    // The answer arrived between two events, so the replay must hand it to the strategy at the same event
    // this run does -- and `RecordedVenue` releases strictly past a timestamp, so a stamp equal to the
    // previous event's own clock would make a replay whose next event carries the same microsecond one
    // event late. One microsecond is the smallest step that says "before this event" in a clock that has
    // microsecond resolution.
    if (live_venue)
    {
        live_venue->set_report_clock(
            [&pipeline]
            {
                const uint64_t now = pipeline.last_event_ts();
                return now > 0 ? now - 1 : 0;
            });
    }
    // The prints are scored against the book's own midpoint, with the same two limits the feed's validator uses: a
    // run that changed them for the feed would otherwise measure its data with one pair of thresholds and report it
    // with another. The config is built here rather than beside the feed because the pipeline is created first and
    // both sides take their limits from it.
    MarketDataValidationConfig validation_config;
    validation_config.validate_incremental_update_fields = !cfg_.fast_validation;
    pipeline.set_trade_reference_limits(validation_config);
    if (resumed)
    {
        // The id sequence continues where the snapshot stopped, because an id the venue has already seen is refused
        // as a duplicate, and nothing is sent before the snapshot's own moment: the market is rebuilt from the
        // file's first line, and the decisions are not repeated.
        pipeline.set_next_order_id(resumed->books.front().next_order_id);
        pipeline.hold_submissions_until(resumed->books.front().last_ts);
    }
    // The documented model is cash only and no margin, so the cash the run starts with is the
    // exposure ceiling the summary measures against, and --max-position decides whether it is
    // enforced. 0, the default, reports the ceiling without blocking anything. It is the same
    // number the ledger opened with, so `--starting-cash=venue` moves the ceiling with the account.
    pipeline.set_collateral(starting_cash_usd, instrument.unit_notional_usd, instrument.quantity_scale,
                            instrument.multiplier);
    pipeline.set_close_out_cross_bps(cfg_.close_out_cross_bps);
    pipeline.set_inv_above_limit(cfg_.inventory_limit_override, cfg_.inv_above_frac);
    pipeline.set_profiler(profiler);
    apply_pipeline_limits(pipeline);
    // The broker's own commission and its floor, which are the only schedule terms the fee model needs at order
    // level rather than per fill: the floor is charged when an order ends, because that is when the order's own
    // total is known.
    pipeline.set_schedule_terms(instrument.fee_per_share, instrument.min_commission_per_order);
    // The adverse-selection gate needs the pipeline to measure what the venue's own prints were worth to a
    // passive fill, and it is the only way the strategy can know it: it never sees the midpoint after a fill.
    pipeline.set_markout_cover(cfg_.markout_cover);
    // The [GATE] line is printed when the run asked for either decision-layer diagnostic, so a run that asks
    // for neither keeps the summary it had.
    pipeline.set_gate_diagnostics(cfg_.markout_cover || cfg_.flatten_band > 0);
    // The equity series behind [PERFORMANCE], sampled where every path already advances the midpoint.
    // Off unless --metrics named it, so a run that does not ask prints the summary it always printed.
    pipeline.set_metrics(cfg_.metrics);
    // Where the round trip between a quote and its cost is measured, for the runs that asked for a horizon
    // other than the default.
    pipeline.set_markout_horizon(cfg_.markout_horizon);
    // The parent order is measured by the pipeline, not read back from the strategy: the [EXECUTION_ALGO]
    // line has to describe the order the run was given, whatever the schedule did with it.
    if (cfg_.has_parent)
        pipeline.set_parent_order(cfg_.parent_side, cfg_.parent_quantity, cfg_.parent_horizon_us);
    // The funding history of the instrument being replayed, applied as the event clock passes each
    // settlement. Optional, and owned here because the pipeline only borrows it.
    FundingRateSeries funding_series;
    if (!cfg_.funding_rates_path.empty())
    {
        funding_series = read_funding_rate_series(to_abs_path(cfg_.funding_rates_path), instrument.symbol);
        if (funding_series.empty())
            throw std::invalid_argument("no funding settlements for " + instrument.symbol + " in " +
                                        cfg_.funding_rates_path);
        pipeline.set_funding_rates(&funding_series);
    }
    double final_mid = 0.0;
    // A venue brings either its own trade archive and a JSON Lines book, or the CSV pair this repository
    // started with, so the two readers are chosen together from the format the depth file reported. A
    // live session brings neither: it has one reader over one socket, and the feed that owns that socket
    // outlives it because it is declared above the L2 feed built below.
    std::unique_ptr<WebSocketFeed> live_feed;
    // The graceful stop: `SIGTERM` only records a request (`common/termination.h`); the three steps run on the consumer
    // thread, where the venue's answers are applied and the order path can be closed without a second thread racing the
    // first. `stop_session` is filled once the feed exists -- a `done` without it would leave a process running with a
    // flat book, the mirror image of the orphan order this exists to prevent.
    SessionShutdown shutdown;
    std::function<void()> stop_session;
    std::unique_ptr<IMarketEventReader> live_events;
    std::unique_ptr<IMarketEventReader> trades_reader;
    std::unique_ptr<IMarketEventReader> depth_reader;
    if (live)
    {
        live_feed = std::make_unique<WebSocketFeed>(
            WebSocketFeed::Endpoint{cfg_.ws_host, cfg_.ws_port, cfg_.ws_target},
            WebSocketFeed::Options{
                .ring_capacity = cfg_.ws_ring_capacity == 0 ? WebSocketFeed::kLiveRingCapacity
                                                           : cfg_.ws_ring_capacity,
                .live_seconds = cfg_.ws_seconds,
                .idle_wait_us = cfg_.idle_wait_us});
        logger.log("[START] step=market-feed endpoint=", cfg_.ws_host, ":", cfg_.ws_port, " target=", cfg_.ws_target);
        live_feed->start();
        live_events = live_feed->event_reader();
        logger.log("[START] step=session (the first event is the next line that matters)");
        // A signalled session ends by stopping the feed it is reading: the consumer's `done` has already cancelled and
        // confirmed, so the only thing left is to let `feed->run()` return.
        stop_session = [&live_feed]
        {
            if (live_feed) live_feed->stop();
        };
    }
    else
    {
        trades_reader = okx ? make_okx_trade_reader(trades_file, instrument.symbol,
                                                    instrument.contract_size,
                                                    instrument.quantity_scale)
                            : make_deribit_trade_reader(trades_file);
        depth_reader = okx ? make_okx_book_reader(depth_file, instrument.symbol,
                                                  instrument.contract_size,
                                                  instrument.quantity_scale)
                           : make_deribit_depth_reader(depth_file);
    }
    // The fifth positional argument of l2_replay has always been a delay in milliseconds, applied as a fixed
    // sleep after every event. That neither reproduces the file's own timing nor scales, so a non-zero value now
    // means "pace this replay" and the speed stays at real time, while --live-pacing is the explicit form and
    // accepts a speed. Zero, which every recorded run passes, still reads the file as fast as it can.
    // A live session is paced by the venue, not by a schedule read from a file, so pacing is off there
    // whatever the flags say: there is no file clock to pace against.
    const ReplayPacing pacing{.enabled = !live && (cfg_.live_pacing || cfg_.delay > 0),
                              .speed = cfg_.live_pacing ? cfg_.live_pacing_speed : 1.0};
    // A recording of the delivered stream, when the run asked for one. It is owned here rather than
    // by the callback because its lifetime is the run's: the two files are opened once, and what
    // they hold is what the feed delivered.
    std::unique_ptr<MarketEventRecorder> recorder;
    if (!cfg_.record_prefix.empty())
        recorder = std::make_unique<MarketEventRecorder>(to_abs_path(cfg_.record_prefix));
    // The graceful stop, on the thread that can see the venue: stop new orders, cancel what it still holds, and end the
    // session once it answers zero. It is a function rather than a block inside the consumer because the consumer only
    // runs when a market event arrives, and a quiet market is exactly the case where a stop must still be acted on --
    // measured 2026-11-27, three times: SIGTERM was recorded, no event came, `TimeoutStopSec=12` expired and systemd
    // SIGKILLed the session with its working orders still at the venue.
    //
    // Once it starts, the sequence drives itself at its own 50 ms clock rather than one step per feed idle tick: the
    // first tick after the signal arms the machine, and a step that returned "not done" must not depend on a hook that
    // may never come again. `shutdown.tick` carries the arming, not this caller -- the machine was driven for two
    // measured stops (2026-12-01, 04:32 and 07:58) without ever being requested, so `advance` answered empty every time
    // and the stop sat at `step=record` until the unit killed it.
    // `shutdown_flushed` is the stop's own first step: the record goes to disk once, before any cancel is sent.
    bool shutdown_flushed = false;
    constexpr auto kShutdownTick = std::chrono::milliseconds(50);
    const auto steady_ms = []()
    {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count());
    };
    const auto advance_shutdown = [&]
    {
        if (!termination::requested() || shutdown.finished()) return;
        while (true)
        {
            // The venue's answers are applied on this thread, so they are applied before the next decision about what is
            // still working: a fill that arrived between two ticks is a position, not an order left to cancel.
            drain_venue();
            pipeline.stop_submissions();
            if (!shutdown_flushed)
            {
                // The first tick of a graceful stop, and the first thing it does is put the record on disk: the steps
                // below talk to a venue that may never answer, and the unit's `TimeoutStopSec` is the hard end of the
                // process. A stop that runs into that deadline takes everything still in the writer's buffer with it --
                // measured 2026-11-30, when the NES seat's stop passed 25 s and the SIGKILL left a 0-byte record. The
                // line also gives a kill a place to be read against, the same way `[START] step=` gives a start one.
                shutdown_flushed = true;
                // The hard escape hatch the unit's TimeoutStopSec cannot give us: a venue call inside this machine can
                // block past every deadline, and a SIGKILL then leaves no ending line at all (measured 2026-12-01,
                // twice: 25 s, no `step=` after `step=record`). The record is on disk already, so a clean exit after the
                // budget leaves one pending order for the next session's startup path to cancel -- the lesser failure.
                // The line it prints is forced, and says so: the venue's side of an at=end comparison is `n/a` because
                // a watchdog that fires is a stop in which the venue was never heard from, and printing the last answer
                // it gave as if it were current is exactly what `status=unknown` exists to prevent. The ledger's side is
                // captured here, on the thread that owns the portfolio, and carried by value.
                std::string forced_recon;
                if (live_venue)
                {
                    const PortfolioMetrics stopping = portfolio.metrics();
                    const std::optional<double> stopped_equity =
                        stopping.marks_complete ? std::optional<double>(stopping.equity) : std::nullopt;
                    const auto* stopped_held = portfolio.find_position(cfg_.symbol);
                    const std::optional<std::int64_t> stopped_position =
                        stopped_held != nullptr ? std::optional<std::int64_t>(stopped_held->quantity)
                                                : std::optional<std::int64_t>(0);
                    const double stopped_tolerance =
                        stopped_equity ? std::max(0.05, 0.0001 * std::abs(*stopped_equity)) : 0.05;
                    const auto [watchdog_venue_unit, watchdog_ledger_unit] = position_units();
                    forced_recon =
                        "[RECON] at=end " +
                        reconcile_equity(std::nullopt, stopped_equity, stopped_tolerance).to_log_string() +
                        " reason=shutdown-watchdog\n[RECON] at=end position " +
                        reconcile_position(std::nullopt, stopped_position, 0, watchdog_venue_unit,
                                           watchdog_ledger_unit)
                            .to_log_string() +
                        " reason=shutdown-watchdog\n";
                }
                std::thread([forced_recon]
                            {
                                std::this_thread::sleep_for(std::chrono::milliseconds(20'000));
                                std::fprintf(stderr, "[SHUTDOWN] step=watchdog elapsed_ms=20000 exit=0\n");
                                std::fputs(forced_recon.c_str(), stderr);
                                std::fflush(stderr);
                                std::_Exit(0);
                            })
                    .detach();
                if (order_log)
                {
                    order_log->recorder().flush();
                    logger.log("[SHUTDOWN] step=record path=", order_log->recorder().path(), " ",
                               order_log->recorder().summary().to_log_string());
                }
                else
                {
                    logger.log("[SHUTDOWN] step=begin (this run writes no order record)");
                }
            }
            const auto cancel_now = shutdown.tick(steady_ms(), pipeline.working_order_ids());
            // The deadline is checked before each write, not only at the top of the tick: a venue slow enough that one
            // cancel takes most of the budget must not be handed the next id, and the write itself is bounded (800 ms,
            // `TcpVenueTransport`) so one call can no longer eat the whole sequence.
            std::size_t cancels = 0;
            for (const uint64_t order_id : cancel_now)
            {
                if (shutdown.expired(steady_ms())) break;
                if (pipeline.cancel_order(order_id)) ++cancels;
            }
            if (cancels > 0 && live_venue)
            {
                // Only after a round of cancels. `settle_queries()` waits up to `query_timeout_ms` (1.5 s by default)
                // for the venue's `PENDING` answer, and asking on every tick turned the shutdown into a run of 1.5 s
                // blocks -- measured 2026-11-27, twice (13 s, no line). The answers themselves still arrive through
                // `drain_venue()` at the top of this loop, which is what applies them; the query's own write now fails
                // inside the same 800 ms bound when the peer has gone.
                live_venue->settle_queries();
            }
            if (shutdown.finished())
            {
                logger.log(shutdown.to_log_string());
                if (stop_session) stop_session();
                return;
            }
            // Its own clock: 50 ms is a fifth of the cancel retry, so a retry round is not stretched by the tick, and a
            // stop that has nothing to do for a moment wakes again without waiting for a market event.
            std::this_thread::sleep_for(kShutdownTick);
        }
    };
    // The one consumer both delivery paths use. It runs on the calling thread either way, which is
    // what makes the threaded path comparable with the direct one rather than merely similar.
    const auto consume = [&](const MarketEvent& event)
    {
            // A live venue's replies first, so a fill that arrived between this event and the last one is in the
            // account before the strategy's next decision reads it.
            drain_venue();
            // The graceful stop, on the thread that can see the venue: stop new orders, cancel what it still holds, and
            // end the session only once it answers zero. A feed that never ends (a live socket) is stopped from here
            // rather than waited out, and a replay that is signalled takes the same path -- nothing live, so `done` at
            // once. A live session also reaches it from the feed's idle tick; a replay never has one.
            advance_shutdown();
            // The recorded venue answers on the recorded clock: a report is released once the run's own clock is past
            // the time it was recorded at, which is why this is here rather than inside the venue.
            if (recorded_venue) recorded_venue->advance_to(market_event_timestamp(event));
            // With two profilers the feed's `start_event()` opens an event in its own instance, so this thread has to
            // open the one its brackets belong to. On the direct path the feed already did it and doing it twice
            // would commit two events per row.
            if (split_profiler) profiler->start_event();
            // The tap sits before the pipeline, so the file is what the feed delivered rather than
            // what the strategy did with it, and a run that dies inside the strategy still holds
            // everything that arrived before the failure.
            if (recorder) recorder->record(event);
            std::visit(
                [&](const auto& value)
                {
                    using Event = std::decay_t<decltype(value)>;
                    if constexpr (std::is_same_v<Event, MarketTrade>)
                        pipeline.process_l2_market_trade(value);
                    else if constexpr (std::is_same_v<Event, MarketDepthSnapshot>)
                    {
                        if (profiler != nullptr) profiler->begin(Stage::BookApply);
                        l2_book.apply_snapshot(value);
                        if (profiler != nullptr) profiler->end(Stage::BookApply);
                        if (profiler != nullptr) profiler->begin(Stage::MarketView);
                        const auto view = l2_book.market_view();
                        if (profiler != nullptr) profiler->end(Stage::MarketView);
                        // The last *valid* midpoint, not the last one: a book whose side emptied is not a mark,
                        // and letting it overwrite a good price is what left a carried position unmarked at the
                        // end of a session.
                        if (const double mid = (view.top.bid_price + view.top.ask_price) / 2.0; mid > 0.0)
                            final_mid = mid;
                        pipeline.process_l2_market_view(view);
                    }
                    else if constexpr (std::is_same_v<Event, IncrementalBookBatch>)
                    {
                        if (profiler != nullptr) profiler->begin(Stage::BookApply);
                        l2_book.apply_incremental_batch(value);
                        if (profiler != nullptr) profiler->end(Stage::BookApply);
                        if (profiler != nullptr) profiler->begin(Stage::MarketView);
                        const auto view = l2_book.market_view();
                        if (profiler != nullptr) profiler->end(Stage::MarketView);
                        if (const double mid = (view.top.bid_price + view.top.ask_price) / 2.0; mid > 0.0)
                            final_mid = mid;
                        pipeline.process_l2_market_view(view);
                    }
                },
                event);
    };

    // Either the direct path or the thread-and-ring one, built from the same readers and the same
    // consumer, so the only thing a reader should be able to tell apart is the [LATENCY] line.
    std::unique_ptr<L2ReplayFeed> feed;
    std::unique_ptr<ThreadedReplayFeed> threaded_feed;
    const std::size_t hand_off_capacity =
        cfg_.ring_capacity == 0 ? ThreadedReplayFeed::kDefaultRingCapacity : cfg_.ring_capacity;
    if (cfg_.feed_thread)
    {
        if (live)
            threaded_feed = std::make_unique<ThreadedReplayFeed>(
                std::move(live_events), consume, pacing, validation_config, hand_off_capacity);
        else
            threaded_feed = std::make_unique<ThreadedReplayFeed>(
                std::move(trades_reader), std::move(depth_reader), consume, pacing, validation_config,
                hand_off_capacity);
    }
    else if (live)
    {
        feed = std::make_unique<L2ReplayFeed>(std::move(live_events), consume, pacing,
                                              validation_config);
    }
    else
    {
        feed = std::make_unique<L2ReplayFeed>(std::move(trades_reader), std::move(depth_reader),
                                              consume, pacing, validation_config);
    }
    if (threaded_feed)
    {
        threaded_feed->set_profiler(feed_profiler);
        // A live session's own clock, on the consumer thread: a quiet market must not be able to postpone a stop. A
        // replay never has one, so the blocking read and every recorded number stay exactly as they were.
        if (live) threaded_feed->set_idle_hook([&] { drain_venue(); advance_shutdown(); }, 100'000);
        threaded_feed->run();
    }
    else
    {
        feed->set_profiler(profiler);
        if (live) feed->set_idle_hook([&] { drain_venue(); advance_shutdown(); }, 100'000);
        feed->run();
    }
    // The venue's fills do not stop when the feed does. A quote cancelled at the last moment can fill at the venue a
    // few milliseconds later, and that report is still queued on the order leg: the demo's session ended short 0.44
    // contracts with the engine believing it was flat, so the close never ran. Drain until the venue is quiet -- bounded,
    // because a venue that keeps talking must not hold the run open -- and then price the end against what is booked.
    if (live_venue)
    {
        const auto quiet_deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
        int quiet_polls = 0;
        while (std::chrono::steady_clock::now() < quiet_deadline && quiet_polls < 10)
        {
            if (drain_venue() == 0) ++quiet_polls;
            else quiet_polls = 0;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    const PacingSummary& pacing_summary =
        threaded_feed ? threaded_feed->pacing_summary() : feed->pacing_summary();
    const MarketDataValidationSummary& validation =
        threaded_feed ? threaded_feed->validation_summary() : feed->validation_summary();
    // A depth input that delivered no depth is not a run that chose not to trade: it is a measurement of nothing, and
    // every number below would be a zero that reads like a result. The file is required in this mode, so an empty or
    // header-only one is an error. A live session is exempt, because "nothing yet" is a state a socket can be in.
    if (!live && validation.depth_snapshots == 0 && validation.incremental_batches == 0)
        throw std::runtime_error("the depth input delivered no depth events: " + depth_file);
    if (pacing.enabled) logger.log("[LIVE] ", pacing_summary.to_log_string());
    if (threaded_feed)
        logger.log("[LATENCY] ", threaded_feed->latency_summary().to_log_string());
    if (recorder)
    {
        // Flushed before the line is logged, because the line's claim is about the files on disk.
        recorder->flush();
        logger.log("[REC] ", recorder->summary().to_log_string(),
                   " trades_path=", recorder->trades_path(), " depth_path=", recorder->depth_path());
    }
    if (recorded_venue)
    {
        // Whatever is still held is released before [WIND-DOWN] and [PNL], so the account is what the session left
        // it as. `flushed` in the line says the market data ended before the recording did.
        recorded_venue->flush();
        logger.log("[ORDER-REPLAY] path=", recorded_venue->path(), " ",
                   recorded_venue->counters().to_log_string());
    }
    // The session's end, before the final mark: closing the position is what makes the [PNL] below a realized
    // result rather than a mark, and pricing the exit is the only way to say what the mark was optimistic by.
    if (cfg_.close_out)
    {
        // A live venue's fill is a report, not a return value: the close needs the same drain the run uses, for a
        // bounded moment, or a filled exit is reported as `no_liquidity=1` and its position stays on the ledger.
        if (live_venue) pipeline.set_venue_pump([&drain_venue] { drain_venue(); });
        const WindDownSummary wind_down = pipeline.close_out(pipeline.last_event_ts());
        if (live_venue) pipeline.set_venue_pump(nullptr);
        if (wind_down.attempted()) logger.log("[WIND-DOWN] ", wind_down.to_log_string());
    }
    if (final_mid > 0.0)
    {
        portfolio.mark_to_market({{cfg_.symbol, final_mid}});
    }
    else if (const PortfolioPosition* carried = portfolio.find_position(cfg_.symbol);
             carried != nullptr && carried->quantity != 0)
    {
        // The feed ended on a book with no bid or offer, so there is no price for the position it left behind. The
        // run finishes and reconciles; what it does not do is print cash as if it were equity -- an unmarked short
        // is a liability, and a reader cannot see one that was valued at zero.
        portfolio.declare_unmarked();
        logger.log("[MARK] missing symbol=", cfg_.symbol, " quantity=", carried->quantity,
                   " reason=no_positive_midpoint equity_is_n/a");
    }
    logger.log("[L2 DATA] events=", validation.events, " trades=", validation.trades,
               " depth_snapshots=", validation.depth_snapshots,
               " incremental_batches=", validation.incremental_batches,
               " incremental_snapshot_batches=", validation.incremental_snapshot_batches,
               crossed_book_suffix(l2_book), trade_reference_suffix(pipeline.trade_reference()));
    // The reduction slice's last period closes here, after the final mark and before the line it prints on: a position
    // still above the boundary when the feed stopped contributes its time and its PnL rather than vanishing.
    pipeline.finalize_inventory_cap();
    logger.log(pipeline.summary().to_log_string());
    if (cfg_.settle_residual)
    {
        // The exit a replay cannot print: `--close-out` above went out against a touch that no print restores, so the
        // position is marked and this line says what handing it over would cost. Its own line, so the [PNL] above
        // keeps the definition every recorded run has.
        const ResidualSettlement settlement =
            pipeline.settle_residual(cfg_.settle_taker_bps, cfg_.settle_slippage_ticks);
        if (settlement.attempted()) logger.log("[SETTLE] ", settlement.to_log_string());
    }
    logger.log("[EXPOSURE] ", pipeline.exposure().to_log_string());
    // The session as this run leaves it, for a process that has to take over. Written last, after the account's
    // final mark, so a snapshot and the summary above describe the same moment.
    if (!cfg_.snapshot_out_path.empty())
    {
        const SessionSnapshot snapshot = capture_session(pipeline, portfolio, instrument.symbol);
        std::string snapshot_error;
        if (!write_snapshot(to_abs_path(cfg_.snapshot_out_path), snapshot, snapshot_error))
            throw std::invalid_argument(snapshot_error);
        const SessionBook& book = snapshot.books.front();
        logger.log("[SNAPSHOT] path=", to_abs_path(cfg_.snapshot_out_path), " symbol=", book.symbol,
                   " last_ts=", book.last_ts, " orders=", book.working_orders.size(),
                   " legs=", snapshot.account.positions.size(), " cash_usd=", snapshot.account.cash);
    }
    if (gateway != nullptr)
    {
        // The client's own account of the order path: what it sent, what it absorbed as a retry, and
        // what it never heard back about. Logged before the broker's line because it is the earlier
        // layer, and a timeout here is the reason the broker below may see a second copy.
        logger.log("[GATEWAY] ", gateway->summary().to_log_string());
    }
    if (broker != nullptr)
    {
        // The broker's own counts, then the two accounts compared: the statement is built from the
        // reports the venue sent and the portfolio from the reports the strategy received, so a fill the
        // strategy never heard about appears here as a disagreement between them.
        logger.log("[BROKER] ", broker->summary().to_log_string());
        logger.log("[RECON] ", reconcile_positions(broker->statement(), portfolio).to_log_string());
    }
    if (live_venue)
    {
        // Whatever arrived after the last event is applied before the summary is written, so [VENUE] and [RECON]
        // describe the same moment. Its own label, because ADR 0005 decision 6 keeps a venue round trip out of
        // [LATENCY]: the fields here count frames and refusals, and this run measures no latency at all.
        drain_venue();
        // The account's own half, asked after the last event and the final mark so both sides describe the same
        // moment. A venue that cannot answer prints `n/a` and `status=unknown` rather than a zero that reads like
        // agreement; a position the ledger could not mark makes the ledger side `n/a` for the same reason.
        const std::optional<double> venue_equity =
            live_venue->refresh_equity() ? live_venue->venue_equity_usd() : std::nullopt;
        // The quantity half of the same question, asked at the same moment: equity cannot see a position the venue
        // closed while the run's report of it was still in flight, and a run that ends like that is not reconciled.
        const std::optional<std::int64_t> venue_position =
            live_venue->refresh_position() ? live_venue->venue_position() : std::nullopt;
        // A report that arrived while the balance was asked for is still the account's, and the comparison below
        // has to be made after it. The query pump leaves reports queued for exactly this drain, and the mark is
        // refreshed because a fill moves cash and a position and `metrics()` reads the mark it was last given.
        drain_venue();
        if (final_mid > 0.0) portfolio.mark_to_market({{cfg_.symbol, final_mid}});
        const auto& counters = live_venue->counters();
        logger.log("[VENUE] endpoint=", cfg_.venue_endpoint, " connected=",
                   live_transport->connected() ? "yes" : "no", " frames_sent=",
                   live_transport->frames_sent(), " frames_received=",
                   live_transport->frames_received(), " orders=", counters.orders_sent,
                   " cancels=", counters.cancels_sent, " refused_by_adapter=",
                   counters.refused_by_adapter, " write_failures=", counters.transport_failures,
                   " reports=", counters.reports_decoded, " dropped=", counters.frames_dropped,
                   " duplicates=", counters.duplicate_reports,
                   " max_orders=", cfg_.venue_max_orders,
                   " max_notional_usd=", cfg_.venue_max_notional_usd,
                   " orders_per_second=", cfg_.venue_orders_per_second,
                   " rate_limited=", counters.rate_limited);
        const PortfolioMetrics account = portfolio.metrics();
        std::optional<double> ledger_equity;
        if (account.marks_complete) ledger_equity = account.equity;
        // The venue marks the position at its own price and the ledger at the last midpoint, so a mark differs by
        // about a basis point of the position, not of the account; one basis point of the account with a cent floor
        // is the width a real accounting break has to exceed, and it is what caught the demo's stale base.
        const double tolerance = ledger_equity ? std::max(0.05, 0.0001 * std::abs(*ledger_equity)) : 0.05;
        logger.log("[RECON] at=end ", reconcile_equity(venue_equity, ledger_equity, tolerance).to_log_string());
        // The venue's quantity against the ledger's, because the equity line above cannot see a position the venue
        // closed while the run's report of it was still in flight. A symbol the ledger never traded is flat.
        const auto* held = portfolio.find_position(cfg_.symbol);
        const std::optional<std::int64_t> ledger_position =
            held != nullptr ? std::optional<std::int64_t>(held->quantity) : std::optional<std::int64_t>(0);
        // The same two unit statements as the start line, from the same one place.
        const auto [venue_unit, ledger_unit] = position_units();
        logger.log("[RECON] at=end position ",
                   reconcile_position(venue_position, ledger_position, 0, venue_unit, ledger_unit)
                       .to_log_string());
        live_transport->disconnect();
    }
    if (order_log)
    {
        // The order leg written down, flushed first because the line's claim is about the file on disk. Read
        // next to `[REC]`, and read differently: that one is the market the run saw, this one is what the run
        // did in it, and it is the only record that can turn a live session into a replay.
        order_log->recorder().flush();
        logger.log("[ORDER-LOG] path=", order_log->recorder().path(), " ",
                   order_log->recorder().summary().to_log_string());
    }
    if (profiler != nullptr)
    {
        // Written straight to stdout rather than through the logger, because --no-output
        // disables the logger and that is the recommended combination for profiling.
        //
        // On the threaded path each thread has its own instance and reports only the stages it brackets, so the two
        // blocks are labelled and the ones a thread never sees print as zero samples. Read them as a split of one
        // event, not as two events: the feed's `read+parse` and the consumer's stages add up to the same work the
        // direct path measures in one block.
        if (split_profiler)
            std::cout << "[PROFILE] thread=feed  (read+parse, validate)\n";
        std::cout << (split_profiler ? feed_profiler->report() : profiler->report()) << std::flush;
        if (split_profiler)
        {
            std::cout << "[PROFILE] thread=consumer  (book-apply, market-view, top-booking, engine,"
                         " queue-acct, strategy)\n";
            std::cout << profiler->report() << std::flush;
        }
    }
    if (live_feed != nullptr)
    {
        // The socket is closed and its receive thread joined before this line is logged, so the
        // counters are the session's final ones rather than a race with a reader still draining.
        live_feed->stop();
        logger.log("[WS] ", live_feed->summary().to_log_string());
    }
}

void Application::run_multi_book_mode() const
{
    // Two instruments, one account. Everything the single-book path builds for itself is built once per symbol
    // -- the book, the decision layer, the venue, the pipeline -- because a pipeline is one engine and one
    // strategy by construction. What is shared is the account, the output files and the delivery path, and the
    // number that only exists at the two-book level is the exposure, which is why it is read here and not by
    // either pipeline.
    Logger logger = make_logger();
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
