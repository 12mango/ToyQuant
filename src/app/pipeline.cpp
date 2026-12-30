#include "pipeline.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <thread>

#include "backtest/performance.h"
#include "common/clock_units.h"
#include "exchange/execution_report.h"
#include "exchange/book_queue.h"
#include "exchange/shadow_state.h"
#include "orderbook/l2_market_view.h"

namespace
{
// Nearest-rank percentile over a copy. One entry per order, so a sort per call is cheaper than anything
// clever, and the rank is rounded to the nearest entry rather than interpolated because the values are
// ratios between two integers and inventing intermediate values would suggest a precision they do not have.
double percentile(std::vector<double> values, double fraction)
{
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    const double position = fraction * static_cast<double>(values.size() - 1);
    const std::size_t index =
        std::min(values.size() - 1, static_cast<std::size_t>(position + 0.5));
    return values[index];
}

}  // namespace

Pipeline::Pipeline(std::ofstream& orders_out, std::ofstream& trades_out, Strategy& strategy,
                   IMatchingEngine& engine, Portfolio& portfolio, double tick_size)
    : ledger_(orders_out, trades_out),
      strategy_(strategy),
      engine_(engine),
      portfolio_(portfolio),
      tick_size_(tick_size),
      fill_accounting_(execution_quality_, accounting_)
{
    engine_.set_report_callback([this](const ExecutionReport& report)
    {
        handle_report(report);
    });
}

Pipeline::~Pipeline()
{
    // Released rather than left behind: the callback captures `this`, and a venue that outlives its client is what
    // a restart is. Everything that wraps the venue already tolerates an empty callback, which is why this is a
    // clear rather than a hand-off to the next pipeline.
    engine_.set_report_callback(IMatchingEngine::ReportCallback{});
}

void Pipeline::adopt_position(int64_t position_units, double mark_px)
{
    // One USD value of the carried position at the adoption mark, from the same collateral figures the report and the
    // gates use. The fill accounting's position is what the never-flip latch and the close-out read.
    const double units = static_cast<double>(position_units) / static_cast<double>(std::max<uint64_t>(1, quantity_scale_));
    const double exposure = std::abs(units) * unit_notional_at(unit_notional_usd_, multiplier_, mark_px);
    fill_accounting_.adopt_position(position_units, exposure);
}

void Pipeline::handle_report(const ExecutionReport& report)
{
    ledger_.trace_report(report, current_ts_, engine_);
    if (report.exec_type == ExecType::Resting)
        ledger_.mark_resting(report, engine_, execution_quality_);
    // A post-only cancel is the venue declining to trade a quote that had already gone through it. Counting it here
    // rather than in the engine puts the number next to the other per-order counts, and it is the one number that
    // says what the flag cost in missed fills rather than what it saved in fees.
    if (report.exec_type == ExecType::Cancelled && report.cancel_reason == CancelReason::PostOnly)
        ++execution_quality_.post_only_cancels;
    if (report.owner == "MarketMaker") portfolio_.apply(report);
    if (report.owner == "MarketMaker" && report.exec_type == ExecType::Trade)
    {
        const FillContext context{.last_mid = last_mid_,
                                  .tick_size = tick_size_,
                                  .unit_notional_usd = unit_notional_usd_,
                                  .multiplier = multiplier_,
                                  .quantity_scale = quantity_scale_,
                                  .starting_cash_usd = starting_cash_usd_,
                                  .quote_cycle = quote_cycle_};
        fill_accounting_.apply(report, context);
        record_taker_measurement(report);
        // Every fill while the parent is being worked is the parent's, because an execution run has no other
        // reason to trade. The measurement closes at the horizon and ignores what arrives after it.
        accounting_.note_parent_fill(report.side == exchange::Side::Buy ? Side::Buy : Side::Sell,
                                      report.price, report.executed_quantity(), report.fee,
                                      report.liquidity_role);
    }
    strategy_.on_order_update(report);
    // The strategy keeps its own position from the same reports. A divergence is silent drift
    // in every quote it sizes, so it is counted here rather than assumed away.
    if (report.owner == "MarketMaker" && strategy_.net_position() != fill_accounting_.position())
        ++strategy_position_mismatches_;
    // The venue's answer to the closing order, noted while it passes: the exit below waits on this same stream, and a
    // refusal is a different fact from a book that showed no size. Measured 2026-11-21 -- a reduce-only sell against an
    // account that was already short is answered `REJECT <id> venue`, and the run reported `no_liquidity=1` for it.
    if (close_order_id_ != 0 && report.order_id == close_order_id_ && report.exec_type == ExecType::Rejected)
        close_refused_ = true;
    if (is_terminal(report.exec_type))
        fill_accounting_.release(
            report.side == exchange::Side::Buy ? Side::Buy : Side::Sell,
            report.remaining_quantity(), true);
    settle_order(report);
    close_metrics_order(report);
    ledger_.write_trade(report);
}

void Pipeline::handle_rejected_order(const exchange::Order& exchange_order,
                                     const StrategyOrder& strategy_order, uint64_t ts)
{
    // The engine refused the order, so nothing rests and no execution report will follow for it. The
    // refusal is reported as a terminal Rejected report rather than as a cancel: the strategy did not ask
    // for it, and a retry policy is allowed to distinguish the two. The same report releases the pending
    // quantity, closes the audit entry and removes the order from the strategy's open set.
    const ExecutionReport rejected{.order_id = strategy_order.order_id,
                                   .side = exchange_order.side,
                                   .exec_type = ExecType::Rejected,
                                   .symbol = strategy_order.symbol,
                                   .price = strategy_order.price,
                                   .quantity = strategy_order.quantity,
                                   .ts = ts,
                                   .owner = "MarketMaker",
                                   .reject_reason = RejectReason::Venue};
    fill_accounting_.release(strategy_order.side, strategy_order.quantity, false);
    ledger_.trace_report(rejected, current_ts_, engine_);
    strategy_.on_order_update(rejected);
    settle_order(rejected);
    // A refusal ends the order as surely as a fill does, so the metrics record is closed here too.
    close_metrics_order(rejected);
}

void Pipeline::process_event(const MarketEvent& event)
{
    accounting_.apply_due_funding(std::visit([](const auto& value) { return value.ts; }, event),
                                  portfolio_, last_mid_);
    const auto exchange = std::visit([](const auto& value) { return value.exchange; }, event);
    if (!exchange.empty())
    {
        if (market_exchange_.empty())
            market_exchange_ = exchange;
        else if (market_exchange_ != exchange)
            throw std::invalid_argument("market event exchange does not match pipeline source");
    }

    std::visit([this](const auto& value) { handle_event(value); }, event);
    // The reduction slice's one sample, after the event's own effects so the position read is the one it left. Off --
    // the default -- is one comparison against a zero boundary.
    record_inventory_above_cap(std::visit([](const auto& value) { return value.ts; }, event));
}


void Pipeline::handle_event(const MarketTrade& trade)
{
    const auto quote_it = latest_quotes_.find(SymbolName{trade.symbol}.id());
    if (quote_it == latest_quotes_.end())
    {
        ++filtered_market_trades_;
        return;
    }
    const BboQuote& quote = quote_it->second;
    const double mid = (quote.bid_price + quote.ask_price) / 2.0;
    const double deviation_bps = std::abs(trade.price - mid) / mid * 10000.0;
    if (deviation_bps > 5.0)
    {
        ++filtered_market_trades_;
        return;
    }
    if (book_queue_ != nullptr) book_queue_->on_trade(trade);
    if (shadow_state_ != nullptr) shadow_state_->on_trade(trade);
    strategy_.on_market_trade(trade, &quote);
    engine_.process_market_trade(trade);
}

void Pipeline::handle_event(const BboQuote& quote)
{
    latest_quotes_[quote.symbol.id()] = quote;
    if (book_queue_ != nullptr) book_queue_->on_bbo(quote);
    if (shadow_state_ != nullptr) shadow_state_->on_bbo(quote);
    engine_.process_bbo(quote);
    // A quote is already a top of book, and this used to prove it by writing the quote into an
    // `OrderBook` and reading it straight back out. What that round trip added was one test,
    // the book's own rule for a quote it can use: both sides positive and not crossed. Doing
    // the conversion here is what lets this class describe its own input without being handed
    // a book, and what lets the L2 path stop building one it never reads.
    const bool usable_quote = quote.bid_price > 0.0 && quote.ask_price > 0.0 &&
                              quote.bid_price <= quote.ask_price;
    const TopOfBook top = usable_quote
                              ? TopOfBook{quote.bid_price, quote.bid_quantity,
                                          quote.ask_price, quote.ask_quantity}
                              : TopOfBook{};
    advance_mid(quote.symbol.str(), quote.ts, (quote.bid_price + quote.ask_price) / 2.0);
    record_inventory_sample();
    process_top_of_book(quote.symbol.str(), quote.ts, top);
}

void Pipeline::handle_event(const MarketDepthSnapshot& snapshot)
{
    (void)snapshot;
}

void Pipeline::handle_event(const IncrementalBookBatch& batch)
{
    (void)batch;
}

void Pipeline::process_top_of_book(const std::string& symbol, uint64_t ts, const TopOfBook& top)
{
    begin_event(ts);
    submit_strategy_actions(ts, strategy_.on_top_of_book(symbol, top));
    // The L1 path has no depth view to sample on, so it samples on its own updates; without this the
    // profile would report that no L1 quote ever moved toward the front, which would be an absence of
    // measurement rather than a fact.
    ledger_.sample_resting(engine_);
}

void Pipeline::process_l2_market_view(const L2MarketView& view)
{
    begin_event(view.ts);
    if (view.top.bid_price > 0.0 && view.top.ask_price > 0.0)
    {
        const BboQuote quote{.ts = view.ts,
                             .symbol = view.symbol,
                             .bid_price = view.top.bid_price,
                             .bid_quantity = view.top.bid_size,
                             .ask_price = view.top.ask_price,
                             .ask_quantity = view.top.ask_size,
                             .exchange = {}};

        profiler_begin(Stage::TopBookKeeping);
        latest_quotes_.insert_or_assign(view.symbol.id(), quote);
        profiler_end(Stage::TopBookKeeping);

        profiler_begin(Stage::Engine);
        // The aggressive path needs the displayed ladder, not only the touch: an order that trades past the best size
        // must pay the levels it consumes. The arrays are the view's own snapshots (top ten levels, best first); the
        // pads past a side's count carry size 0 and the engine drops them.
        std::array<ExternalLevel, L2MarketView::kSnapshotLevels> bids{};
        std::array<ExternalLevel, L2MarketView::kSnapshotLevels> asks{};
        std::size_t bid_count = 0;
        std::size_t ask_count = 0;
        for (std::size_t i = 0; i < L2MarketView::kSnapshotLevels; ++i)
        {
            if (view.bid_levels[i].price > 0.0 && view.bid_levels[i].size > 0.0)
                bids[bid_count++] = ExternalLevel{view.bid_levels[i].price,
                                                  static_cast<uint64_t>(view.bid_levels[i].size)};
            if (view.ask_levels[i].price > 0.0 && view.ask_levels[i].size > 0.0)
                asks[ask_count++] = ExternalLevel{view.ask_levels[i].price,
                                                  static_cast<uint64_t>(view.ask_levels[i].size)};
        }
        if (book_queue_ != nullptr)
            book_queue_->on_l2_depth(view.symbol.str(), bids.data(), bid_count, asks.data(), ask_count);
        if (shadow_state_ != nullptr)
            shadow_state_->on_l2_depth(view.symbol.str(), bids.data(), bid_count, asks.data(), ask_count, view.ts);
        engine_.process_l2_depth(quote, bids.data(), bid_count, asks.data(), ask_count);
        profiler_end(Stage::Engine);

        // The report callback runs inside process_l2_top and reads last_mid_, so this
        // update has to stay after that call.
        profiler_begin(Stage::TopBookKeeping);
        advance_mid(view.symbol.str(), view.ts, (view.top.bid_price + view.top.ask_price) / 2.0);
        record_market_prints();
        profiler_end(Stage::TopBookKeeping);
    }

    profiler_begin(Stage::QueueAccounting);
    record_queue_activity();
    profiler_end(Stage::QueueAccounting);

    profiler_begin(Stage::Strategy);
    submit_strategy_actions(view.ts, strategy_.on_l2_market_view(view));
    profiler_end(Stage::Strategy);

    // Sampled last, so the row describes the queue the way this event left it: the engine has already
    // applied whatever quantity changes the view implied.
    ledger_.trace_sample("view", view.ts, engine_);
    ledger_.sample_resting(engine_);
    // The reduction slice's sample, on the same rule the generic path uses: after the event's own effects.
    record_inventory_above_cap(view.ts);
}

void Pipeline::process_l2_market_trade(const MarketTrade& trade)
{
    begin_event(trade.ts);
    // The print against the book it arrived into. This is the L2 half of the check `MarketDataValidator` runs on the
    // L1 path, where a best bid and offer arrive beside the trades and supply the reference; here the book is the
    // reference and the two failure modes are separated: a midpoint that is missing or older than the limit is
    // `stale`, which on these windows means the depth input stopped before the trade file did, and only a print
    // against a current midpoint can be `dislocated`. Neither drops the print -- let the engine have it and count
    // rather than filter, because a print far from the midpoint on a depth book is a sweep, not a bad tick, and
    // dropping it would move every fill in the run instead of describing it.
    if (last_mid_ <= 0.0 || trade.ts > last_mid_ts_ + max_reference_age_us_)
    {
        ++trade_reference_.stale;
    }
    else
    {
        const double absolute_deviation = std::abs(trade.price - last_mid_);
        const bool dislocated =
            use_abs_trade_deviation_
                ? (absolute_deviation > max_trade_deviation_abs_ &&
                   absolute_deviation > max_trade_deviation_ticks_ * trade_reference_tick_)
                : (absolute_deviation / last_mid_ * 10000.0 > max_trade_deviation_bps_);
        if (dislocated) ++trade_reference_.dislocated;
    }
    if (accounting_.market_markouts_enabled() && trade.aggressor_side != Side::Unknown &&
        last_mid_ > 0.0)
    {
        // The passive side of an aggressive sell is a resting bid, and a quote of ours there is exactly what the
        // print would have traded with. The distance is measured the way the fill buckets measure it, so the two
        // can be read against each other.
        const bool at_least_a_tick_away =
            std::abs(trade.price - last_mid_) >= std::max(tick_size_, PRICE_TICK_SIZE);
        const Side passive_side = trade.aggressor_side == Side::Sell ? Side::Buy : Side::Sell;
        accounting_.note_market_print(passive_side, trade.price, trade.quantity, quote_cycle_,
                                      (passive_side == Side::Buy ? 0 : 2) +
                                          (at_least_a_tick_away ? 0 : 1));
    }
    if (book_queue_ != nullptr) book_queue_->on_trade(trade);
    if (shadow_state_ != nullptr) shadow_state_->on_trade(trade);
    strategy_.on_market_trade(trade);
    engine_.process_market_trade(trade);
    ledger_.trace_sample("trade", trade.ts, engine_);
    ledger_.sample_resting(engine_);
    // The reduction slice's sample: a fill is the event that most often moves the position across the boundary, so this
    // is the one entry point it cannot be missing from.
    record_inventory_above_cap(trade.ts);
}

PortfolioExposure Pipeline::exposure() const
{
    return portfolio_.exposure(latest_marks());
}

std::unordered_map<std::string, double> Pipeline::latest_marks() const
{
    // The marks are the midpoints of the last quote each symbol showed. A quote with a missing side is skipped
    // rather than guessed at: the account then values that leg at zero and still reports its quantity, which is
    // the honest reading of a run that never saw a two-sided market in that symbol.
    std::unordered_map<std::string, double> marks;
    for (const auto& [symbol_id, quote] : latest_quotes_)
    {
        (void)symbol_id;
        if (quote.bid_price > 0.0 && quote.ask_price > 0.0)
            marks[quote.symbol.str()] = 0.5 * (quote.bid_price + quote.ask_price);
    }
    return marks;
}

RunSummary Pipeline::summary() const
{
    // The account's result. `realized_pnl` is what completed, which is the part a market maker chose to
    // close, and `unrealized_pnl` is the position it was still holding when the input ended: the first is
    // the quoting result and the second is the bet the run left open, and the two are worth different
    // conclusions, so both are reported and neither is called "the PnL".
    PnlSummary pnl =
        RunAccounting::pnl_summary(portfolio_, fill_accounting_.maker_notional_usd(),
                                   fill_accounting_.trade_reports());
    // One book's own result: the pipeline is built for one instrument, so a single quoted symbol is the book, and a
    // run that carries several books prints this per book. Left empty when the pipeline saw no quote or more than
    // one symbol, which is what keeps a single-book run on the account's line.
    //
    // The name comes from the quote and not from the map's key: the map is keyed by the interned id, and `std::string`
    // would have accepted that id as a single character rather than refusing it.
    PnlSummary book_pnl;
    std::string book_symbol;
    if (latest_quotes_.size() == 1)
    {
        book_symbol = latest_quotes_.begin()->second.symbol.str();
        book_pnl = RunAccounting::pnl_summary_of(portfolio_, book_symbol, last_mid_,
                                                 fill_accounting_.maker_notional_usd(),
                                                 fill_accounting_.trade_reports());
    }
    // The longest waiting order that is still in the book: the audit map holds the open orders, so the
    // maximum over it names the quote whose queue is worth watching. It has survived every requote the run
    // made.
    const auto [longest_working_id, longest_working_cycles] =
        ledger_.longest_working_order(quote_cycle_);
    return {.submitted_orders = submitted_orders_,
            .submitted_quantity = submitted_quantity_,
            .cancel_requests = cancel_requests_,
            .trade_reports = fill_accounting_.trade_reports(),
            .trade_report_quantity = fill_accounting_.trade_report_quantity(),
            .queue_ahead_consumed = engine_.queue_ahead_consumed(),
            .buy_queue_ahead_levels_cleared = engine_.queue_ahead_levels_cleared(Side::Buy),
            .sell_queue_ahead_levels_cleared = engine_.queue_ahead_levels_cleared(Side::Sell),
            .buy_queue_from_quantity_changes =
                engine_.queue_ahead_from_quantity_changes(Side::Buy),
            .sell_queue_from_quantity_changes =
                engine_.queue_ahead_from_quantity_changes(Side::Sell),
            .filtered_market_trades = filtered_market_trades_,
            .fill_rate = metrics::compute_fill_rate(
                submitted_quantity_, fill_accounting_.trade_report_quantity()),
            .cancel_rate = metrics::compute_cancel_rate(submitted_orders_, cancel_requests_),
            .position_limit = risk_pipeline_.position_limit(),
            .strategy_net_position = strategy_.net_position(),
            .strategy_position_mismatches = strategy_position_mismatches_,
            .risk_rejected_orders = risk_pipeline_.risk_rejected_orders(),
            .max_exposure_limit_usd = risk_pipeline_.max_exposure_limit_usd(),
            .hard_limit_rejections = risk_pipeline_.hard_limit_rejections(),
            .kill_switch_loss_usd = risk_pipeline_.kill_switch_loss_usd(),
            .kill_switch_triggered = risk_pipeline_.kill_switch_triggered(),
            .kill_switch_ts = risk_pipeline_.kill_switch_ts(),
            .kill_switch_rejected_orders = risk_pipeline_.kill_switch_rejected_orders(),
            .kill_switch_closed_quantity = kill_switch_closed_quantity_,
            .kill_switch_close_bps = kill_switch_close_bps_,
            .risk_controls_requested =
                risk_pipeline_.fat_finger_enabled() || risk_pipeline_.rate_limit_enabled(),
            .fat_finger_bps = risk_pipeline_.fat_finger_bps(),
            .max_orders_per_second = risk_pipeline_.max_orders_per_second(),
            .order_burst = risk_pipeline_.order_burst(),
            .fat_finger_rejections = risk_pipeline_.fat_finger_rejections(),
            .rate_limited_orders = risk_pipeline_.rate_limited_orders(),
            .starting_cash_usd = starting_cash_usd_,
            .max_abs_exposure_usd = fill_accounting_.max_abs_exposure_usd(),
            .exposure_over_collateral_fills =
                fill_accounting_.exposure_over_collateral_fills(),
            .working_orders = strategy_.working_order_count(),
            .portfolio = portfolio_.metrics(),
            .pnl = pnl,
            .book_pnl = book_pnl,
            .book_symbol = book_symbol,
            .metrics_requested = metrics_requested_,
            .performance = accounting_.performance_summary(),
            .round_trips = RunAccounting::round_trip_summary(
                portfolio_.closed_trades(), fill_accounting_.taker_notional_usd(),
                fill_accounting_.traded_notional_usd(), starting_cash_usd_),
            .long_round_trips =
                RunAccounting::side_round_trip_summary(portfolio_.closed_trades(), exchange::Side::Buy),
            .short_round_trips =
                RunAccounting::side_round_trip_summary(portfolio_.closed_trades(), exchange::Side::Sell),
            .taker = accounting_.taker_summary(),
            .execution_algo = accounting_.parent_summary(),
            .strategy = strategy_.metrics(),
            .execution_quality = execution_quality_,
            .funding_requested = accounting_.funding_requested(),
            // A settlement the replay never reached leaves the consumed count short of the file, which is
            // visible here and is the honest reading: the series is longer than the window.
            .funding = {.points = accounting_.funding_points(),
                        .span_hours = accounting_.funding_span_hours(),
                        .sum_rate = accounting_.funding_sum_rate(),
                        .annualized_rate = accounting_.funding_annualized_rate(),
                        .settlements = accounting_.funding_settlements(),
                        .flow_usd = accounting_.funding_flow_usd()},
            .gate_diagnostics_requested = gate_diagnostics_,
            .gate = {.fill_buy_near_ticks = accounting_.markout_estimate().buy_near_ticks,
                     .fill_buy_far_ticks = accounting_.markout_estimate().buy_far_ticks,
                     .fill_sell_near_ticks = accounting_.markout_estimate().sell_near_ticks,
                     .fill_sell_far_ticks = accounting_.markout_estimate().sell_far_ticks,
                     .fill_samples = accounting_.markout_estimate().samples,
                     .market_buy_near_ticks = accounting_.print_markout_average_ticks()[1],
                     .market_buy_far_ticks = accounting_.print_markout_average_ticks()[0],
                     .market_sell_near_ticks = accounting_.print_markout_average_ticks()[3],
                     .market_sell_far_ticks = accounting_.print_markout_average_ticks()[2],
                     .market_samples = accounting_.print_samples(),
                     .markout_gate_skips = strategy_.markout_gate_skips(),
                     .max_spread_skips = strategy_.max_spread_skips(),
                     .flatten_orders = strategy_.flatten_orders(),
                     .flatten_quantity = strategy_.flatten_quantity()},
            .trace_requested = ledger_.trace_requested(),
            .first_fill_order_id = ledger_.first_fill_order_id(),
            .longest_wait_filled_order_id = ledger_.longest_wait_filled_order_id(),
            .longest_wait_filled_cycles = ledger_.longest_wait_filled_cycles(),
            .longest_wait_working_order_id = longest_working_id,
            .longest_wait_working_cycles = longest_working_cycles,
            .queue_profile_orders = ledger_.queue_profile_orders(),
            .queue_zero_orders = ledger_.queue_zero_orders(),
            .queue_min_fraction_p50 = percentile(ledger_.queue_min_fractions(), 0.50),
            .queue_min_fraction_p10 = percentile(ledger_.queue_min_fractions(), 0.10),
            .queue_end_fraction_p50 = percentile(ledger_.queue_end_fractions(), 0.50),
            .queue_trace = ledger_.trace_rows()};
}

void Pipeline::submit_strategy_actions(uint64_t ts, std::vector<StrategyOrder> orders)
{
    // A resumed session rebuilds the market from the file's first line and starts trading where the snapshot left
    // off. Nothing is sent before that moment -- not even a cancel -- because a new process has no quotes of its
    // own to pull, and the orders the old one left are resolved by the recovery rather than by the strategy.
    if (hold_submissions_until_ > 0 && ts <= hold_submissions_until_) return;

    for (uint64_t order_id : strategy_.cancel_requests())
    {
        if (!ledger_.begin_cancel(order_id, engine_)) continue;
        ++cancel_requests_;
        engine_.cancel_order(order_id);
    }

    // An amend the strategy asked for. The engine's own when it has one -- the venue's endpoint, which keeps the order
    // alive and pays one round trip instead of two -- and otherwise the cancel this run would have sent anyway, so the
    // book sees the same event and only the round trip differs. The ledger is not told about an amend: an amended order
    // is still the same working order, at a new price.
    for (const auto& amend : strategy_.amend_requests())
    {
        if (engine_.supports_amend())
            engine_.amend_order(amend.order_id, amend.price, amend.quantity);
        else if (ledger_.begin_cancel(amend.order_id, engine_))
        {
            ++cancel_requests_;
            engine_.cancel_order(amend.order_id);
        }
    }

    // The graceful stop's first half, and the reason it sits here: the strategy's cancels and amends above have already
    // gone out, so a signalled session keeps pulling what it holds while placing nothing new.
    if (stop_submissions_) return;

    // The switch is checked once a cycle, after the strategy's own cancels and before its orders. The account
    // metrics are read only when the switch is armed, which keeps a run that does not ask for it on the path
    // it was on before the control existed.
    if (risk_pipeline_.kill_switch_loss_usd() > 0.0 && !risk_pipeline_.kill_switch_triggered())
    {
        const auto account = portfolio_.metrics();
        risk_pipeline_.begin_cycle(account.realized_pnl + account.unrealized_pnl, ts);
        // The latch closing is the moment the run has decided to stop trading, and a book that still holds something
        // is not stopped, it is stopped and exposed. Close it here, once, through the same order path everything else
        // uses -- and the gate lets this one through because it reduces rather than adds.
        if (risk_pipeline_.kill_switch_triggered())
        {
            const WindDownSummary halted = send_close_order(ts);
            kill_switch_closed_quantity_ = halted.closed_quantity;
            kill_switch_close_bps_ = halted.total_bps;
        }
        if (risk_pipeline_.kill_switch_triggered() && kill_switch_reduce_only_)
            strategy_.set_kill_mode(KillMode::ReduceOnly);
    }
    // Phase 1 never-flip latch: the strategy's per-view state (ReduceOnly/WindDown/over-cap/over-exposure/kill) is
    // the last line at the pipeline too; a strategy bug cannot add an order while this is set.
    risk_pipeline_.set_exits_only(strategy_.exits_only_required());

    // What the rest of the account already holds, for the hard cap, which is the account's rather than this
    // book's. Read once a cycle instead of once an order: the number belongs to the other books, and this cycle's
    // own submissions are not part of it. A run with one book never calls this, so the cap there reads zero here
    // and every recorded number stays where it was.
    if (account_marks_)
    {
        std::unordered_map<std::string, double> marks = account_marks_();
        // This book's own symbols are the ones it has quotes for, and leaving them out is what makes the number
        // "the rest": the account read at the other legs' marks values this leg at zero.
        for (const auto& entry : latest_quotes_) marks.erase(entry.second.symbol.str());
        account_other_exposure_usd_ = portfolio_.exposure(marks).gross_usd;
    }

    for (auto& order : orders)
    {
        // The adapter's session budget is a ceiling, not a refusal stream: once it is spent, the rest of this view's
        // quotes are not built into orders, recorded or refused. Cancels and amends above, the kill-switch close and
        // the close-out path are untouched -- a reduce-only exit remains reachable after the latch.
        if (engine_.session_cap_reached()) break;
        const auto quote_it = latest_quotes_.find(SymbolName{order.symbol}.id());
        submit_order(order, ts, quote_it != latest_quotes_.end() ? &quote_it->second : nullptr);
    }
}

RiskContext Pipeline::make_risk_context(const BboQuote* quote, uint64_t ts) const
{
    RiskContext context;
    context.position = fill_accounting_.position();
    context.pending_buy_quantity = fill_accounting_.pending_buy_quantity();
    context.pending_sell_quantity = fill_accounting_.pending_sell_quantity();
    context.quantity_scale = std::max<uint64_t>(1, quantity_scale_);
    context.unit_notional_usd = unit_notional_usd_;
    context.multiplier = multiplier_;
    context.quote = quote;
    context.account_other_exposure_usd = account_other_exposure_usd_;
    context.now_seconds = seconds_of(ts);
    return context;
}

void Pipeline::submit_order(StrategyOrder& order, uint64_t ts, const BboQuote* quote)
{
    const RiskContext risk_context = make_risk_context(quote, ts);

    const RiskPipeline::Decision risk_decision = risk_pipeline_.check(order, risk_context);
    if (!risk_decision.allowed)
    {
        strategy_.on_order_rejected(order, RiskPipeline::reason_name(risk_decision.reason));
        return;
    }

    // The position gate reserves what it lets through, because those orders can still fill. The rule is
    // unchanged: the reservation happens only when the gate is on.
    if (risk_pipeline_.position_limit() > 0 && order.quantity > 0)
        fill_accounting_.reserve(order.side, order.quantity);
    order.order_id = next_order_id_++;
    if (time_in_force_override_) order.time_in_force = time_in_force_;
    // The price the order decided at, which is the midpoint of the quote in hand, or the last one the run
    // saw when the strategy submitted without a fresh quote. It is recorded here because the fill's own
    // arrival is the only other moment this number exists, and by then the decision has been made.
    const double decision_mid =
        quote != nullptr ? (quote->bid_price + quote->ask_price) / 2.0 : last_mid_;
    if (metrics_requested_ && decision_mid > 0.0)
    {
        const double units = static_cast<double>(order.quantity) /
                             static_cast<double>(std::max<uint64_t>(1, quantity_scale_));
        metrics_orders_.insert_or_assign(
            order.order_id,
            MetricsOrder{.side = order.side,
                         .arrival_mid = decision_mid,
                         .decision_usd =
                             units * unit_notional_at(unit_notional_usd_, multiplier_, decision_mid),
                         .ordered_quantity = order.quantity,
                         .start_cycle = quote_cycle_,
                         // Only the orders whose time in force makes them aggressive are measured for
                         // implementation shortfall: a resting quote we cancel did not miss a fill, it
                         // declined one, and counting its unfilled quantity would drown the IOC cost this
                         // line exists to show.
                         .aggressive = order.time_in_force == TimeInForce::Ioc ||
                                       order.time_in_force == TimeInForce::Fok});
    }
    auto exchange_order = OrderLedger::to_exchange_order(order, ts, "MarketMaker");
    // The run's own add-liquidity-only setting, applied the way `--time-in-force` is: the flag overrides the
    // strategy's own choice for every quote, and leaving it unset leaves the strategy's choice alone. A reduce-only
    // order is the exception, because it is a deliberate trade rather than a quote: a flatten's taker order carries its
    // own add-liquidity setting (off) and forcing post-only on it cancels it before it can pay the spread that removing
    // the risk is worth -- measured 2026-12-12, `--flatten-band` under `--post-only` sent 11,757 flatten orders in one
    // day, every one of them cancelled as post-only, and no taker fill at all.
    if (post_only_override_ && !order.reduce_only) exchange_order.post_only = true;
    ++submitted_orders_;
    submitted_quantity_ += order.quantity;
    if (quote != nullptr) record_quote_observation(order, *quote);
    ledger_.write_order(ts, order);
    strategy_.on_order_submitted(order);
    accounting_.note_parent_child();
    ledger_.open_order(order.order_id, quote_cycle_, execution_quality_);
    ledger_.trace_submit(order, ts, engine_);
    const uint64_t rejected_before = engine_.rejected_orders();
    engine_.send_order(exchange_order);
    if (engine_.rejected_orders() != rejected_before)
    {
        handle_rejected_order(exchange_order, order, ts);
    }
}

std::string WindDownSummary::to_log_string() const
{
    std::ostringstream stream;
    stream << "symbol=" << symbol << " position=" << position << " closed=" << closed_quantity
           << " residual=" << residual << " notional_usd=" << notional_usd
           << " spread_bps=" << spread_bps << " fees_usd=" << fees_usd << " fees_bps=" << fees_bps
           << " total_bps=" << total_bps;
    if (refused) stream << " refused=1";
    if (no_liquidity) stream << " no_liquidity=1";
    if (grew) stream << " grew=" << grew_quantity;
    return stream.str();
}

WindDownSummary Pipeline::close_out(uint64_t ts, bool deliver_at_end)
{
    return send_close_order(ts, deliver_at_end);
}

ResidualSettlement Pipeline::settle_residual(double taker_bps, double slippage_ticks) const
{
    ResidualSettlement settlement;
    const int64_t position = fill_accounting_.position();
    // A flat run has nothing to hand over, and a line saying so would be noise on every run that asked for the
    // screen and did not need it.
    if (position == 0 || latest_quotes_.empty()) return settlement;
    const BboQuote& quote = latest_quotes_.begin()->second;
    if (quote.bid_price <= 0.0 || quote.ask_price <= 0.0) return settlement;

    const double mid = 0.5 * (quote.bid_price + quote.ask_price);
    const double units = static_cast<double>(std::llabs(position)) /
                         static_cast<double>(std::max<uint64_t>(1, quantity_scale_));
    const double tick = std::max(tick_size_, PRICE_TICK_SIZE);
    const double slip = std::max(0.0, slippage_ticks) * tick;
    // A long is sold against the bid and a short is bought from the offer, each one tick further away than the touch:
    // a handover that cannot wait is filled at the price that clears it rather than at the one that looks fair.
    const double settle_price = position > 0 ? quote.bid_price - slip : quote.ask_price + slip;
    if (settle_price <= 0.0) return settlement;

    const double unit_value_at_mark = unit_notional_at(unit_notional_usd_, multiplier_, mid);
    const double unit_value_at_settle = unit_notional_at(unit_notional_usd_, multiplier_, settle_price);
    const double notional_at_mark = units * unit_value_at_mark;

    settlement.position = position;
    settlement.mark_price = mid;
    settlement.settle_price = settle_price;
    settlement.taker_bps = std::max(0.0, taker_bps);
    settlement.slippage_ticks = std::max(0.0, slippage_ticks);
    settlement.slippage_usd = notional_at_mark * std::abs(mid - settle_price) / mid;
    settlement.fees_usd = units * unit_value_at_settle * settlement.taker_bps / 10000.0;
    settlement.cost_usd = settlement.slippage_usd + settlement.fees_usd;

    const double maker_notional = fill_accounting_.maker_notional_usd();
    if (maker_notional > 0.0)
    {
        settlement.cost_bps = settlement.cost_usd / maker_notional * 10000.0;
        // The marked result with the handover taken out of it, on the denominator every other bps here uses.
        const PnlSummary pnl =
            RunAccounting::pnl_summary(portfolio_, maker_notional, fill_accounting_.trade_reports());
        settlement.net_after_settle_usd = pnl.net_pnl_usd - settlement.cost_usd;
        settlement.net_after_settle_bps = settlement.net_after_settle_usd / maker_notional * 10000.0;
    }
    return settlement;
}

double Pipeline::marked_net_usd()
{
    // Marked at the moment it is read. `advance_mid` marks the account only when the kill switch is armed (so every
    // unarmed run keeps the path it had), and a slice that read entry values for an open position would report the
    // realized drift of a position it is supposed to price as a carry. Only a run that asked for the slice reaches here,
    // so no recorded line moves.
    const std::unordered_map<std::string, double> marks = latest_marks();
    if (!marks.empty()) portfolio_.mark_to_market(marks);
    const double maker_notional = fill_accounting_.maker_notional_usd();
    if (maker_notional <= 0.0) return 0.0;
    return RunAccounting::pnl_summary(portfolio_, maker_notional, fill_accounting_.trade_reports()).net_pnl_usd;
}

void Pipeline::record_inventory_above_cap(uint64_t ts)
{
    // Named on the summary even when nothing crosses, so a run that asked and was never above the boundary reads as a
    // zero rather than as a silence -- the two are different facts and a reader cannot tell them apart otherwise.
    execution_quality_.inv_above_frac = inv_above_frac_;
    if (ts != 0) last_sample_ts_ = ts;
    if (inv_above_frac_ <= 0.0 || inv_above_cap_units_ <= 0 || ts == 0) return;
    const double boundary = inv_above_frac_ * static_cast<double>(inv_above_cap_units_);
    const bool above = static_cast<double>(std::llabs(fill_accounting_.position())) >= boundary;
    if (above == above_cap_) return;
    const double maker_notional = fill_accounting_.maker_notional_usd();
    const uint64_t units_per_second = std::max<uint64_t>(1, clock_units_per_second(ts));
    if (above)
    {
        above_cap_ = true;
        above_since_ts_ = ts;
        above_open_pnl_ = marked_net_usd();
        return;
    }
    // Leaving the boundary: the period's book time is banked in the clock's own unit, and its PnL as the difference
    // between two marks of the run's own net -- so the number says what the position was worth while it was above the
    // boundary, not what its fills paid.
    above_cap_ = false;
    if (ts > above_since_ts_)
        execution_quality_.seconds_above_inv_frac +=
            static_cast<double>(ts - above_since_ts_) / static_cast<double>(units_per_second);
    if (maker_notional > 0.0) pnl_above_usd_ += marked_net_usd() - above_open_pnl_;
}

void Pipeline::finalize_inventory_cap()
{
    execution_quality_.inv_above_frac = inv_above_frac_;
    if (above_cap_)
    {
        const uint64_t last = last_sample_ts_;
        const uint64_t end = last > above_since_ts_ ? last : above_since_ts_;
        if (end > above_since_ts_)
            execution_quality_.seconds_above_inv_frac += static_cast<double>(end - above_since_ts_) /
                                                        static_cast<double>(std::max<uint64_t>(
                                                            1, clock_units_per_second(end)));
        pnl_above_usd_ += marked_net_usd() - above_open_pnl_;
        above_cap_ = false;
    }
    // One denominator for all of it, the run's maker notional -- the same one `net_bps` is divided by, so the share of
    // `net_bps` accrued above the cap is the ratio of the two figures and needs no second conversion.
    const double maker_notional = fill_accounting_.maker_notional_usd();
    if (maker_notional > 0.0) execution_quality_.pnl_bps_above_cap = pnl_above_usd_ / maker_notional * 10'000.0;
}


WindDownSummary Pipeline::send_close_order(uint64_t ts, bool deliver_at_end)
{
    WindDownSummary summary;
    int64_t position = fill_accounting_.position();
    if (position == 0 || latest_quotes_.empty()) return summary;
    const BboQuote& quote = latest_quotes_.begin()->second;
    const std::string& symbol = quote.symbol.str();
    if (quote.bid_price <= 0.0 || quote.ask_price <= 0.0) return summary;

    const int wait_ms = std::max(0, close_out_wait_ms_);
    // A live close pulls the strategy's quotes before it sends the exit. A quote that fills while the exit is working
    // is a position on the other side -- the demo's last run ended short one contract exactly that way -- so the
    // cancels go first and the exit is sized against the position left after them and after any fill they raced. A
    // replay has no pump and no working quote to pull here, and its exit keeps the synchronous read the recorded
    // numbers were taken with.
    if (venue_pump_)
    {
        for (const SessionOrder& working : ledger_.working_orders())
        {
            if (!ledger_.begin_cancel(working.id, engine_)) continue;
            ++cancel_requests_;
            engine_.cancel_order(working.id);
        }
        for (int waited = 0; waited < wait_ms && !ledger_.working_orders().empty(); waited += 10)
        {
            venue_pump_();
            if (ledger_.working_orders().empty()) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        position = fill_accounting_.position();
        if (position == 0) return summary;
    }

    const double mid = 0.5 * (quote.bid_price + quote.ask_price);
    const double quantity = static_cast<double>(std::llabs(position));
    const double units = quantity / static_cast<double>(std::max<uint64_t>(1, quantity_scale_));
    const double notional = units * unit_notional_at(unit_notional_usd_, multiplier_, mid);
    const double touch = position > 0 ? quote.bid_price : quote.ask_price;
    // A live venue's book is not the market leg's last snapshot, so a close at the touch can be on the wrong side of
    // the venue's best price and fill nothing. The band puts the limit through the book; the venue fills at its own
    // best price, and the band is the ceiling this summary reports rather than the fill.
    const double cross = close_out_cross_bps_ > 0.0 ? close_out_cross_bps_ / 10'000.0 : 0.0;
    const double exit_price = cross > 0.0 ? (position > 0 ? mid * (1.0 - cross) : mid * (1.0 + cross)) : touch;

    summary.symbol = symbol;
    summary.position = position;
    summary.notional_usd = notional;
    // The exit is priced against the mark, so the number is what the mark was optimistic by: a long is sold at the
    // bid (or through it by the band), and the distance from the midpoint is what the account was pretending not to
    // pay -- the half spread at 0, the band's ceiling otherwise.
    summary.spread_bps = mid > 0.0 ? std::abs(exit_price - mid) / mid * 10'000.0 : 0.0;

    // An IOC that crosses the touch: it takes what the venue displays and cancels the rest, because a closing order
    // that rests has not closed anything. On a live run it is a reduce-only market order instead: the venue's size is
    // the whole-contract round-up of the position and `reduceOnly` caps it, so a fractional position is closed and a
    // wide book cannot refuse the exit for its price. The replay keeps the limit order every recorded number was
    // taken with.
    StrategyOrder order(position > 0 ? Side::Sell : Side::Buy, symbol, exit_price,
                        static_cast<uint64_t>(std::llabs(position)), 0);
    order.time_in_force = TimeInForce::Ioc;
    // A live flatten is a reduce-only market order; in replay the same order is an IOC limit at the band. Under a
    // global --post-only override the flag would cancel it before it could cross (a post-only IOC never fills), so
    // --flatten-reduce-only marks the order reduce-only here too and the override leaves it alone.
    order.reduce_only = venue_pump_ != nullptr || flatten_reduce_only_;
    const uint64_t submitted_before = submitted_orders_;
    const double cash_before = portfolio_.metrics().cash;
    const double fees_before = portfolio_.metrics().fees_paid;
    // The id this submission will take, read before it: an in-process matcher and a stand-in venue both report inside
    // `submit_order`, so an id noted afterwards would be too late to attribute the refusal to this exit.
    close_order_id_ = next_order_id();
    close_refused_ = false;
    // The close-out/kill exit is itself the reducing order the latch exists to protect; a stale latch or a pending
    // quantity in a replay must not refuse it. Bypass the latch for this one submission and restore it.
    const bool exits_latch = risk_pipeline_.exits_only();
    risk_pipeline_.set_exits_only(false);
    submit_order(order, ts, &quote);
    risk_pipeline_.set_exits_only(exits_latch);
    if (submitted_orders_ == submitted_before)
    {
        // A pre-trade control refused it. The account is therefore still open and the caller has to be able to see
        // that, or a refused close would read exactly like a finished one. No id was taken, so none is watched.
        close_order_id_ = 0;
        summary.refused = true;
        summary.residual = position;
        return summary;
    }

    // A replay's close after the feed has ended has no later event to advance the order with: its arrival is one
    // latency past the tape's last event, and without a delivery the order stays in flight and the run reports a
    // position it actually closed. With --flatten-reduce-only the exit is the reduce-only market order the live venue
    // receives, so deliver it here against the last book the tape left. Flag-off runs keep the recorded convention:
    // the post-only IOC is cancelled or never lands and the residual settles at the end-of-day bid.
    if (deliver_at_end && flatten_reduce_only_ && !venue_pump_) engine_.deliver_pending_order(close_order_id_);

    // In-process the fill is already on the book. On a live venue it is a report that arrives after the placement is
    // acknowledged, and only the caller's drain books it: without this wait a close that filled at the venue would be
    // reported `closed=0 no_liquidity=1`, and its position left on the ledger. The budget is bounded because a book with
    // no size must still return the residual it kept, and it is live-only because a replay's fill is synchronous.
    for (int waited = 0; venue_pump_ && fill_accounting_.position() == position && waited < wait_ms; waited += 10)
    {
        venue_pump_();
        if (fill_accounting_.position() != position) break;
        // A refused order has no fill coming, so the wait is over the moment the venue says so rather than at its end.
        if (close_refused_) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    const int64_t after = fill_accounting_.position();
    const int64_t closed = std::llabs(position) - std::llabs(after);
    summary.closed_quantity = closed > 0 ? static_cast<uint64_t>(closed) : 0;
    summary.residual = after;
    // A quote that filled while the exit was working is a position on the other side, and the subtraction above reads it
    // as nothing having closed. Saying so is the difference between a report and a rumour: the exit did not meet an empty
    // book, it lost a race it cannot win.
    //
    // Deliberately not re-sized and re-sent: a growth during the close means the session no longer knows what it holds,
    // and the answer this project chose is to stop and say so -- one attempt, the position left on the ledger, the line
    // naming it -- rather than to loop a re-sizing state machine over a venue that has just proved it is faster than the
    // client. The operator reads the line and restarts from a checked account.
    const int64_t grew = std::llabs(after) - std::llabs(position);
    if (grew > 0)
    {
        summary.grew = true;
        summary.grew_quantity = static_cast<uint64_t>(grew);
    }
    const double closed_units = static_cast<double>(summary.closed_quantity) /
                                static_cast<double>(std::max<uint64_t>(1, quantity_scale_));
    const double closed_notional = closed_units * unit_notional_at(unit_notional_usd_, multiplier_, mid);
    summary.fees_usd = portfolio_.metrics().fees_paid - fees_before;
    // Both costs against the notional that was actually closed, so a partial close is not credited with the fee of a
    // full one and the two numbers stay comparable with every other basis-point figure in this project.
    summary.fees_bps = closed_notional > 0.0 ? summary.fees_usd / closed_notional * 10'000.0 : 0.0;
    if (order.reduce_only && closed_notional > 0.0)
    {
        // A market order has no band to report. What it paid is the cash it moved, net of the fee the ledger already
        // charged: for a long exit that is the proceeds, for a short exit the cost, and the distance from the
        // position's mark is the slippage the exit actually paid. A fill better than the mark is not a negative cost
        // in this line -- `spread_bps` is what the exit gave up -- so it floors at zero.
        const double cash_delta = portfolio_.metrics().cash - cash_before;
        const double realized = position > 0 ? cash_delta + summary.fees_usd : -(cash_delta + summary.fees_usd);
        const double signed_bps = position > 0 ? (closed_notional - realized) / closed_notional
                                               : (realized - closed_notional) / closed_notional;
        summary.spread_bps = std::max(0.0, signed_bps * 10'000.0);
    }
    summary.total_bps = summary.spread_bps + summary.fees_bps;
    // Three things can happen to a closing order and they are not the same fact: it fills, the venue's book shows no
    // size, or the venue refuses it outright. A refusal is the one that says the account is open by the venue's own
    // judgment rather than by the book's, and it arrives on the stream above.
    if (summary.closed_quantity == 0)
    {
        if (close_refused_)
            summary.refused = true;
        else
            summary.no_liquidity = true;
    }
    close_order_id_ = 0;
    return summary;
}

void Pipeline::settle_order(const ExecutionReport& report)
{
    const double owed =
        ledger_.on_report(report, quote_cycle_, execution_quality_, quantity_scale_,
                          commission_per_unit_, min_commission_per_order_);
    // Charged to the leg it came from, so a two-book run's per-book result carries the commission floors too.
    if (owed > 0.0) portfolio_.charge_fee(owed, report.symbol);
}

void Pipeline::record_taker_measurement(const ExecutionReport& report)
{
    const auto metrics_it = metrics_orders_.find(report.order_id);
    if (metrics_it == metrics_orders_.end()) return;
    MetricsOrder& order = metrics_it->second;
    order.filled_quantity += report.executed_quantity();
    order.fees_usd += report.fee;
    if (order.arrival_mid <= 0.0 || report.price <= 0.0) return;

    const double units = static_cast<double>(report.executed_quantity()) /
                         static_cast<double>(std::max<uint64_t>(1, quantity_scale_));
    const double unit_value = unit_notional_at(unit_notional_usd_, multiplier_, order.arrival_mid);
    // Signed as a cost: a buy above the decision price and a sell below it are both money paid away, so the
    // filled part of an implementation shortfall and the arrival slippage are the same quantity.
    const double signed_move = report.side == exchange::Side::Buy
                                   ? report.price - order.arrival_mid
                                   : order.arrival_mid - report.price;
    const double slippage_usd = units * unit_value * signed_move / order.arrival_mid;
    order.filled_usd += slippage_usd;

    if (report.liquidity_role != LiquidityRole::Taker) return;
    accounting_.note_taker_fill(
        {.side = report.side == exchange::Side::Buy ? Side::Buy : Side::Sell,
         .price = report.price,
         .quantity = report.executed_quantity(),
         .slippage_ticks = signed_move / std::max(tick_size_, PRICE_TICK_SIZE),
         .slippage_bps = signed_move / order.arrival_mid * 10000.0,
         .slippage_usd = slippage_usd,
         .quote_cycle = quote_cycle_});
}

void Pipeline::close_metrics_order(const ExecutionReport& report)
{
    const auto metrics_it = metrics_orders_.find(report.order_id);
    if (metrics_it == metrics_orders_.end() || !is_terminal(report.exec_type)) return;
    const MetricsOrder order = metrics_it->second;
    metrics_orders_.erase(metrics_it);
    if (!order.aggressive) return;
    accounting_.note_aggressive_order({.side = order.side,
                                       .decision_mid = order.arrival_mid,
                                       .ordered_quantity = order.ordered_quantity,
                                       .filled_quantity = order.filled_quantity,
                                       .filled_usd = order.filled_usd,
                                       .fees_usd = order.fees_usd,
                                       .decision_usd = order.decision_usd,
                                       .start_cycle = order.start_cycle});
}

void Pipeline::begin_event(uint64_t ts)
{
    accounting_.apply_due_funding(ts, portfolio_, last_mid_);
    current_ts_ = ts;
}

void Pipeline::advance_mid(const std::string& symbol, uint64_t ts, double mid)
{
    last_mid_ = mid;
    last_mid_ts_ = ts;
    ++quote_cycle_;
    // The kill switch reads realised plus unrealised, and an account that is never marked carries its loss inside the
    // position rather than in the PnL: a run bleeding through an open position would never reach the limit, because
    // `unrealized_pnl` stays at zero until the run's final mark. So the account is marked each cycle -- but only when
    // the switch is armed, which leaves every run that did not ask for one on exactly the path it had.
    //
    // The mark covers the whole book and not this symbol: `mark_to_market` values the positions it is given prices
    // for and leaves the others out of the total, so a one-symbol mark on a two-book account would understate equity
    // by the other leg's holding.
    if (risk_pipeline_.kill_switch_loss_usd() > 0.0)
    {
        std::unordered_map<std::string, double> marks = latest_marks();
        marks[symbol] = mid;
        portfolio_.mark_to_market(marks);
    }
    // The equity sample is taken after the engine has processed this event, so it marks the account the
    // view is about to trade against. `equity_at` is read-only: the kill switch reads realized plus
    // unrealized in the middle of an event, and a sample that moved either would make that a race with
    // the measurement.
    if (metrics_requested_) accounting_.note_equity(ts, portfolio_.equity_at({{symbol, mid}}));
    // The parent's clock: it opens at the first midpoint the run sees and closes at its deadline, which is
    // when the quantity it never got is charged at the market of that moment.
    if (accounting_.parent_requested())
    {
        if (!accounting_.parent_started())
            accounting_.start_parent(ts, mid, unit_notional_usd_, multiplier_, quantity_scale_);
        else if (accounting_.parent_horizon_reached(ts))
            accounting_.finish_parent(ts, mid);
        else
            accounting_.observe_parent_mid(ts, mid);
    }
    // The report callback pushes a markout for every fill, but only this drain closes them, so on the
    // L2 path adverse selection used to stay at zero however many fills there were. Both paths use the
    // same five-cycle horizon.
    accounting_.drain_mature_markouts(quote_cycle_, last_mid_, tick_size_, unit_notional_usd_,
                                      multiplier_, quantity_scale_, execution_quality_);
    // The taker drift and the shortfall's opportunity term resolve on the same event, at their own horizons.
    if (metrics_requested_)
        accounting_.drain_taker_measurements(quote_cycle_, last_mid_, tick_size_, unit_notional_usd_,
                                             multiplier_, quantity_scale_);
}

void Pipeline::record_inventory_sample()
{
    const double abs_inventory = static_cast<double>(std::abs(fill_accounting_.position()));
    ++inventory_samples_;
    execution_quality_.average_abs_inventory +=
        (abs_inventory - execution_quality_.average_abs_inventory) /
        static_cast<double>(inventory_samples_);
}

void Pipeline::record_market_prints()
{
    if (!accounting_.market_markouts_enabled()) return;
    // A print at or through a price is what a resting quote there would have traded with, so its
    // markout is the adverse selection a quote at that distance would have suffered. Unlike our own
    // fills it exists from the first event rather than from the first one we win.
    accounting_.drain_mature_prints(quote_cycle_, last_mid_, tick_size_);
    accounting_.publish_markout_estimate(execution_quality_, strategy_);
}

void Pipeline::record_queue_activity()
{
    const uint64_t buy_queue = engine_.queue_ahead_consumed(Side::Buy);
    const uint64_t sell_queue = engine_.queue_ahead_consumed(Side::Sell);
    if (buy_queue > last_buy_queue_ahead_consumed_)
    {
        strategy_.on_queue_activity(Side::Buy, buy_queue - last_buy_queue_ahead_consumed_);
        last_buy_queue_ahead_consumed_ = buy_queue;
    }
    if (sell_queue > last_sell_queue_ahead_consumed_)
    {
        strategy_.on_queue_activity(Side::Sell, sell_queue - last_sell_queue_ahead_consumed_);
        last_sell_queue_ahead_consumed_ = sell_queue;
    }
}

void Pipeline::record_quote_observation(const StrategyOrder& order, const BboQuote& quote)
{
    const double reference = order.side == Side::Buy ? quote.bid_price : quote.ask_price;
    const double distance = order.side == Side::Buy ? reference - order.price
                                                     : order.price - reference;
    ++execution_quality_.quote_observations;
    execution_quality_.total_quote_distance += std::max(0.0, distance);
    execution_quality_.total_quote_distance_ticks +=
        std::max(0.0, distance) / std::max(tick_size_, PRICE_TICK_SIZE);
    if (distance <= 0.5 * std::max(tick_size_, PRICE_TICK_SIZE))
        ++execution_quality_.bbo_quote_observations;
    // At the touch means the quote joined the venue's own best price, where the displayed queue
    // is deepest and the flow actually arrives; behind it means the spread protects the quote
    // while the queue in front clears. The two accounts are what a fill-rate question needs:
    // a low fill count means something different for each of them.
    if (distance <= 0.0)
        ++execution_quality_.quote_at_touch_orders;
    else
        ++execution_quality_.quote_behind_touch_orders;
}
