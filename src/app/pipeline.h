#pragma once

#include <atomic>
#include <deque>
#include <fstream>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "app/fill_accounting.h"
#include "app/order_ledger.h"
#include "app/risk_pipeline.h"
#include "app/run_accounting.h"
#include "app/run_summary.h"
#include "common/funding.h"
#include "exchange/matching_engine.h"
#include "common/market_event.h"
#include "market/market_data_validator.h"
#include "orderbook/top_of_book.h"
#include "strategy/strategy.h"
#include "utils/stage_profiler.h"

// The live session's order-id seed (2026-12-10): the engine's order id is the venue's `clOrdId`, and a live process
// starts its sequence at 1 -- a restart re-issues ids the venue may still hold, which it refuses with
// `venue:51016 client order id already exists`. A wall-clock millisecond value is unique per start, positive and
// digit-only; a replay keeps its 1..N sequence, so the recorded runs are unchanged.
inline uint64_t live_order_id_seed(int64_t epoch_ms)
{
    return epoch_ms > 0 ? static_cast<uint64_t>(epoch_ms) : 1;
}

class BookQueueState;
class ShadowState;

class Pipeline
{
   public:
    // The coordinator takes what it drives and nothing else. It used to take an `IOrderBook&` as well,
    // for the one branch that turns a `BboQuote` into a top of book, which made every caller build a book:
    // the L2 path built one it never touched. The conversion is the pipeline's own now.
    Pipeline(std::ofstream& orders_out, std::ofstream& trades_out, Strategy& strategy,
             IMatchingEngine& engine, Portfolio& portfolio, double tick_size = PRICE_TICK_SIZE);

    // The venue's report callback points into this object, so it is released when the pipeline goes: a venue that
    // outlives its client is exactly what a restart looks like, and an engine still holding the callback would be
    // calling into freed memory the moment anything happened at that venue.
    ~Pipeline();

    void process_event(const MarketEvent& event);
    void process_top_of_book(const std::string& symbol, uint64_t ts, const TopOfBook& top);
    void process_l2_market_view(const L2MarketView& view);
    void process_l2_market_trade(const MarketTrade& trade);
    RunSummary summary() const;

    // The book's exposure at the latest quotes this pipeline has seen. The pipeline is where the two halves
    // meet -- one mid per symbol, and an account that already keys positions by symbol -- so this is the read
    // that turns them into the gross and net numbers a multi-instrument book is judged by, without a second
    // copy of the valuation arithmetic.
    PortfolioExposure exposure() const;

    // The midpoints `exposure` values at, one per symbol this pipeline has seen a two-sided quote for. It is
    // public because a run that carries several books into one account has to read all of them at once: one
    // pipeline only ever sees its own symbol, so its own `exposure` would value every other leg at zero.
    std::unordered_map<std::string, double> latest_marks() const;

    // The clock of the last event this pipeline was given. A snapshot stores it because a resumed run has to know
    // where to start trading again.
    uint64_t last_event_ts() const
    {
        return current_ts_;
    }

    // The next order id, and the one setting that lets a resumed session continue it: an id the venue has already
    // seen would be refused as a duplicate, so a new process cannot start from one and hope.
    uint64_t next_order_id() const
    {
        return next_order_id_.load();
    }

    void set_next_order_id(uint64_t id)
    {
        next_order_id_.store(id);
    }

    // The orders this run still has at the venue, for a snapshot. `Pipeline` forwards to the ledger, which is the
    // only owner of order state.
    std::vector<SessionOrder> working_orders() const
    {
        return ledger_.working_orders();
    }

    // A resumed run replays the file from its first line so the book is the one the snapshot was taken against,
    // and withholds its own orders until the clock passes this moment: the market is rebuilt, the decisions are
    // not repeated. A timestamp of zero, the default, holds nothing.
    void hold_submissions_until(uint64_t ts)
    {
        hold_submissions_until_ = ts;
    }

    // The first half of a graceful stop: no new order leaves this process after it. The strategy keeps deciding and its
    // cancels keep flowing -- a stop that also muted the cancels would be the opposite of one.
    void stop_submissions()
    {
        stop_submissions_ = true;
    }

    [[nodiscard]] bool submissions_stopped() const { return stop_submissions_; }

    // The second half: cancel the named orders through the engine, which is the venue adapter in a live session, and say
    // how many the ledger accepted. The ids come from `working_order_ids()`, so what is cancelled is what this process
    // believes it still has resting rather than what a strategy happened to remember.
    std::size_t cancel_orders(const std::vector<uint64_t>& order_ids)
    {
        std::size_t sent = 0;
        for (uint64_t order_id : order_ids)
            if (cancel_order(order_id)) ++sent;
        return sent;
    }

    // One order of that sweep, so the stop can check its own deadline between two writes: a venue that takes a second
    // per cancel must not be handed the next id after the sequence's budget is gone. `cancel_orders` is this in a loop,
    // and the two count the same way.
    bool cancel_order(uint64_t order_id)
    {
        if (!ledger_.begin_cancel(order_id, engine_)) return false;
        ++cancel_requests_;
        engine_.cancel_order(order_id);
        return true;
    }

    // The ids behind `working_orders()`, for a caller that cancels rather than reports (the graceful stop).
    std::vector<uint64_t> working_order_ids() const
    {
        std::vector<uint64_t> ids;
        for (const auto& order : ledger_.working_orders()) ids.push_back(order.id);
        return ids;
    }

    // Where the marks of the *whole* account come from, for a run that carries several books into it. A pipeline
    // knows one symbol and cannot value the other legs, but the hard exposure cap belongs to the account, so this
    // is how much of it the other books have already used. Unset -- which is every single-book run -- leaves the
    // cap comparing this book alone, exactly as it did before.
    void set_account_marks(std::function<std::unordered_map<std::string, double>()> provider)
    {
        account_marks_ = std::move(provider);
    }

    // A live venue fills asynchronously: its report reaches the ledger through the caller's drain, so a close that
    // read the position straight after submitting the order would call a filled exit empty and leave the position on
    // the ledger. The pump is that drain; the close-out uses it for a bounded wait. Unset -- every replay -- leaves the
    // synchronous read exactly as it was.
    void set_venue_pump(std::function<void()> pump) { venue_pump_ = std::move(pump); }
    // Whether a pump is installed. The close-out keeps a pump it did not install (the session pump of a live run)
    // instead of clearing it: clearing it sent every later kill-switch close down the replay branch, where the global
    // --post-only override turns the flatten into a post-only limit order that never fills (audit 2026-12-24).
    [[nodiscard]] bool has_venue_pump() const { return static_cast<bool>(venue_pump_); }

    // How long the close waits for that report, in milliseconds. 1000 is the live default; a test shortens it, so the
    // bound is a measured property rather than a sleep in a test.
    void set_close_out_wait_ms(int ms) { close_out_wait_ms_ = ms; }

    // The session's end, priced. A run that stops with a position on the book has marked it at the last midpoint and
    // called the difference PnL; nobody can close at the midpoint, so this sends the position out as an IOC at the
    // touch and reports what the exit cost -- the half spread it gave up and the taker fee it paid, in basis points
    // of the notional. It runs after the feed has finished and before the final mark, so the account it reports is a
    // closed one. `deliver_at_end` is for the close that runs after the feed has ended: a replay's in-process venue
    // holds the order until its arrival time, and with the last event already behind it that moment never comes, so
    // with --flatten-reduce-only the reduce-only market order is delivered here against the last book (the exit the
    // live venue receives, at most one latency stale). Flag-off replays keep the recorded convention: the post-only
    // IOC is cancelled or never lands and the residual settles at the end-of-day bid.
    WindDownSummary close_out(uint64_t ts, bool deliver_at_end = false);
    // What the position left at the end would cost to hand over, priced the way a session that has to be flat would
    // pay it: the far side of the touch, moved `slippage_ticks` past it, and a taker fee on the notional. `close_out`
    // above cannot price that in a replay -- an IOC at the touch finds no counterparty once the input ends, so the
    // exit fills nothing and the residual is marked again -- and this is the screen that stands in for it.
    ResidualSettlement settle_residual(double taker_bps, double slippage_ticks) const;

    // How far through the touch a close may cross, in basis points of the midpoint. 0, the default, sends the IOC at
    // the touch, which is the in-process engine's own book and the number every recorded run uses. A live venue's book
    // is not the market leg's last snapshot: a touch from a second ago can be on the wrong side of the venue's best
    // price, and the IOC then closes nothing (`no_liquidity=1`). A small band puts the limit through the venue's book;
    // the fill is still the venue's own best price, so the band is the ceiling the summary reports, not the price.
    void set_close_out_cross_bps(double bps) { close_out_cross_bps_ = bps; }
    // From --flatten-reduce-only: mark a flatten order reduce-only in replay so a global --post-only override does
    // not cancel it (a live flatten already is reduce-only). Off by default; a recorded run's settled numbers stand.
    void set_flatten_reduce_only(bool enabled) { flatten_reduce_only_ = enabled; }
    // The in-session reduction slice: the boundary is `frac * cap_units`, where `cap_units` is the same
    // `--inventory-limit` the strategy is held to, and it is sampled where the pipeline sees the position -- every
    // event, after its own effects. The risk gate's own position limit is a *different* number (an exposure ceiling),
    // which is why the cap is passed here rather than inferred. 0 (the default) measures nothing and changes no line.
    void set_inv_above_limit(int64_t cap_units, double frac)
    {
        inv_above_cap_units_ = cap_units > 0 ? cap_units : 0;
        inv_above_frac_ = frac > 0.0 ? frac : 0.0;
        if (inv_above_cap_units_ == 0) inv_above_frac_ = 0.0;
    }
    // Closes the last period, from the run's end: a position still above the boundary when the feed stops contributes its
    // time and its PnL, instead of vanishing with an open period.
    void finalize_inventory_cap();
    uint64_t filtered_market_trades() const
    {
        return filtered_market_trades_;
    }

    // Where the prints are checked against the book, and how hard: a print whose midpoint is older than
    // `max_age_ms` counts as stale.  On the perp/legacy path one further than `max_deviation_bps` from a fresh
    // midpoint is dislocated; on binary outcome instruments (polymarket/kalshi) the run sets
    // `use_abs_trade_deviation` and the ruler is probability space: the distance must exceed BOTH
    // `max_trade_deviation_abs` and `max_trade_deviation_ticks` ticks.  The defaults are the validator's own, so a
    // pipeline built without this call counts the same way the feed would, and the coordinator passes its config so a
    // run has one pair of limits rather than two.
    void set_trade_reference_limits(const MarketDataValidationConfig& config)
    {
        max_reference_age_us_ = config.max_bbo_age_ms * 1000;
        max_trade_deviation_bps_ = config.max_trade_deviation_bps;
        use_abs_trade_deviation_ = config.use_abs_trade_deviation;
        max_trade_deviation_abs_ = config.max_trade_deviation_abs;
        max_trade_deviation_ticks_ = config.max_trade_deviation_ticks;
        trade_reference_tick_ = config.trade_price_tick > 0.0 ? config.trade_price_tick : tick_size_;
    }

    // The prints the L2 path was given and how they agreed with the book: `stale` for a midpoint that was
    // missing or too old, `dislocated` for a fresh midpoint the print was far from.
    const TradeReferenceSummary& trade_reference() const
    {
        return trade_reference_;
    }

    const ExecutionQualityMetrics& execution_quality() const
    {
        return execution_quality_;
    }

    // Pre-trade position limit in quantity units. 0, the default, disables the gate, and the run then
    // reports how far the position went and how often the marked exposure passed the collateral
    // instead of blocking anything. A positive value refuses any order that would leave the position,
    // counting resting orders that could still fill, outside +/- the limit.
    void set_position_limit(int64_t limit)
    {
        risk_pipeline_.set_position_limit(limit);
    }

    // The hard exposure cap in USD and the loss at which the run stops and closes out. See the flags of the same
    // names: the cap is in dollars rather than shares because the same share count is three times the exposure on a
    // thousand dollar share, and a latched switch exits the position it was holding rather than only refusing orders.
    void set_hard_exposure_limit_usd(double limit)
    {
        risk_pipeline_.set_hard_exposure_limit_usd(limit);
    }

    void set_kill_switch_loss_usd(double loss)
    {
        risk_pipeline_.set_kill_switch_loss_usd(loss);
    }

    // The loss latch's reduce-only mode: the strategy is told to keep a clamped closing side instead of the whole book
    // going quiet; the pipeline's own exits_only gate still refuses every adding order.
    void set_kill_switch_reduce_only(bool on) { kill_switch_reduce_only_ = on; }

    // The two controls the non-market-making line added: a price band around the current midpoint, in
    // basis points, and a token bucket on submissions. Both are off at zero.
    void set_fat_finger_bps(double bps)
    {
        risk_pipeline_.set_fat_finger_bps(bps);
    }

    void set_order_rate_limit(double orders_per_second, uint64_t burst)
    {
        risk_pipeline_.set_order_rate_limit(orders_per_second, burst);
    }

    // Applies one time in force to every order the strategy submits. `override_order` is false unless the
    // run named the flag, which leaves a strategy's own choice intact by default.
    void set_time_in_force(TimeInForce tif, bool override_order)
    {
        time_in_force_ = tif;
        time_in_force_override_ = override_order;
    }

    // Add-liquidity-only on every order the run sends, which is the venue's own rule rather than the strategy's:
    // an order that would trade on arrival is cancelled instead, so a quote that arrived after the market went
    // through it pays nothing rather than the taker rate. Off unless the run names it.
    void set_post_only(bool enabled)
    {
        post_only_override_ = enabled;
    }

    // The adapter's cumulative refusals (engine units): the heartbeat reads it to say when a refusal storm, not a
    // quiet book, is what the session is doing (2026-12-11 audit).
    std::uint64_t refused_by_adapter() const { return engine_.rejected_orders(); }

    // The adapter's session order budget is spent. The strategy-order loop stops on this before building another
    // submission or recording an order row, while the strategy's cancels, the kill switch and the close-out path stay
    // reachable: a session cap is a ceiling, not a refusal stream (2026-12-18).
    bool session_cap_reached() const { return engine_.session_cap_reached(); }

    bool kill_switch_triggered() const
    {
        return risk_pipeline_.kill_switch_triggered();
    }

    // The orders this run has sent, the count `[PNL]` reports as `submitted_orders`. Read by the live heartbeat to
    // age the last quote without calling `summary()`, which copies the run's accounting once per event.
    uint64_t submitted_orders() const
    {
        return submitted_orders_;
    }

    // The share schedule terms a broker charges at order level rather than per fill: the commission per unit,
    // and the floor one order's commission has under it. Both zero by default, so a run that sets nothing
    // charges exactly what it charged before the floor could be modelled. The commission is the broker's own
    // per-share term and not the venue's rate, because a broker's floor is a floor on its commission.
    void set_schedule_terms(double commission_per_unit, double min_commission_per_order)
    {
        commission_per_unit_ = commission_per_unit;
        min_commission_per_order_ = min_commission_per_order;
    }

    // Collateral report inputs: the cash the run started with, the USD value of one quantity unit
    // where 0 means the traded price is the unit value (the spot case), and the quantity scale the
    // instrument counts in. The scale matters because quantities are raw instrument units: one BTCUSDT
    // unit is a millionth of a BTC, so a notional computed from raw quantities is a million times too
    // large, which is exactly what the first version of these fields reported.
    void set_collateral(double starting_cash_usd, double unit_notional_usd,
                        uint64_t quantity_scale = 1, double multiplier = 1.0)
    {
        starting_cash_usd_ = starting_cash_usd;
        unit_notional_usd_ = unit_notional_usd;
        quantity_scale_ = quantity_scale == 0 ? 1 : quantity_scale;
        multiplier_ = multiplier;
    }

    // Phase 3 (stateless Exchange-SSOT start): seed the fill accounting with the adopted venue position and its
    // adoption mark, after `set_collateral` and before the first event. The pipeline's gates, its peak-exposure
    // report and the close-out read the fill accounting's position rather than the strategy's, so a carried position
    // must be seeded there too or the never-flip latch refuses its closing side and the close-out sees flat. A flat
    // start never calls it, leaving the accounting flat and every existing run bit-identical.
    void adopt_position(int64_t position_units, double mark_px);

    // Optional per-stage timing. The profiler is owned by the caller and has to outlive
    // the pipeline. Passing nullptr, which is the default, keeps the hot path unchanged.
    void set_profiler(StageProfiler* profiler)
    {
        profiler_ = profiler;
    }

    // The funding history of the instrument being replayed, owned by the caller like the profiler. The
    // pointer is non-const because the pipeline advances the series' consumption cursor as the replay passes
    // each settlement; the series itself is unchanged, so a caller can read it afterwards.
    //
    // Passing nullptr, which is the default, is what every recorded run does, and it keeps the summary byte
    // for byte what it was: a run without a funding series prints no [FUNDING] line at all.
    //
    // With a series, the pipeline applies one settlement each time the event clock passes one, on the
    // positions as they stand and at the last price the run has seen for the instrument. The position is
    // exact — no event between the settlement and the event that follows it could have changed it — and
    // the mark is the nearest causal one, since the settlement instant itself is not in the event stream.
    void set_funding_rates(FundingRateSeries* series)
    {
        accounting_.set_funding_rates(series);
    }

    // Turn on the measurement the adverse-selection gate needs: what the market's own prints were worth to a
    // passive fill at each distance from the midpoint. Off by default, because it is a per-trade cost and a run
    // that does not ask for the gate must behave and print exactly as it did before.
    void set_markout_cover(bool enabled)
    {
        accounting_.set_markout_cover(enabled);
    }

    // Print the [GATE] line: the measured markouts and the counters the decision layer keeps about what it
    // refused and what it flattened. Set by a caller that asked for either gate, so a run that asks for neither
    // produces exactly the output it produced before either existed.
    void set_gate_diagnostics(bool enabled)
    {
        gate_diagnostics_ = enabled;
    }

    // Turn on the equity series the [PERFORMANCE] line is derived from. Off by default: it marks the whole
    // book on every event whose midpoint advances, which is a per-event cost, and a run that does not ask
    // must behave and print exactly as it did before the flag existed.
    //
    // The same switch turns on the round-trip recording behind [ROUND_TRIPS]. Both are measurements of the
    // account rather than of an order, and both are off unless a run asks for them, so the flag names one
    // decision: measure this run's account, not only its orders.
    void set_metrics(bool enabled)
    {
        metrics_requested_ = enabled;
        portfolio_.record_closed_trades(enabled);
    }

    // The quote-cycle horizon the passive markouts and the shortfall's opportunity term resolve at. 5 is the
    // default and the count this project has always used; naming it makes a comparison at 20 or 60 cycles a
    // flag rather than a rebuild. It carries no other effect: the taker edge reports its own three horizons.
    void set_markout_horizon(uint64_t cycles)
    {
        accounting_.set_markout_horizon(cycles);
    }

    // The parent's deadline in the caller's clock. `ticks_per_second` says which unit that clock counts, and zero derives
    // it from the first event's timestamp (`common/clock_units.h`): the L2 path is milliseconds on an OKX cut and
    // microseconds on the Deribit fixtures, so a caller that assumed one of them put a two-hour deadline eighty-three days
    // out and the `[EXECUTION_ALGO]` line reported `span_seconds=0 complete=0` on every OKX window (measured 2026-11-26).
    // The L1 path keeps its explicit 1'000 because it converts the horizon itself.
    void set_parent_order(Side side, uint64_t quantity, uint64_t horizon_ticks,
                          uint64_t ticks_per_second = 0)
    {
        accounting_.set_parent_order({.side = side,
                                      .quantity = quantity,
                                      .horizon_us = horizon_ticks,
                                      .ticks_per_second = ticks_per_second});
    }

    // Names one order whose queue is worth watching. 0, the default, traces nothing. A trace turns a
    // total into a sequence: the strategy's intent, the queue the order joined behind, every change in
    // that queue, and the fill or the cancel that ended it. It is the only view this project offers of a
    // mechanism rather than of its sum, and it is what makes the queue model legible instead of asserted.
    // The optional observer that receives this pipeline's L2 views and market trades for the order record's
    // book-side queue columns (`--log-book-queue`). Null, the default, is every run that did not ask for the columns:
    // no hook is called and no number in the run moves. It is a writer's input, never a strategy input.
    void set_book_queue(BookQueueState* state) { book_queue_ = state; }
    // The V1 observation/shadow state (`--log-shadow-state`), fed the same L2 views and trades as the book-side
    // queue observer, plus the order-lifecycle hooks the recording engine calls. Null, the default, is every run
    // that did not ask for the shadow columns: no hook is called and no number in the run moves.
    void set_shadow_state(ShadowState* state) { shadow_state_ = state; }

    void set_trace_order(uint64_t order_id)
    {
        ledger_.set_trace_order(order_id);
    }

   private:
    void profiler_begin(Stage stage)
    {
        if (profiler_ != nullptr) profiler_->begin(stage);
    }

    void profiler_end(Stage stage)
    {
        if (profiler_ != nullptr) profiler_->end(stage);
    }

    // One named entry point per MarketEvent alternative. The dispatch itself stays in process_event; these
    // overloads keep a new event type or a new non-MM path from having to edit an if-constexpr chain.
    void handle_event(const MarketTrade& trade);
    void handle_event(const BboQuote& quote);
    void handle_event(const MarketDepthSnapshot& snapshot);
    void handle_event(const IncrementalBookBatch& batch);
    void submit_strategy_actions(uint64_t ts, std::vector<StrategyOrder> orders);
    // The report fan-out: ledger, portfolio, risk reservation, execution metrics and strategy callbacks.
    // It is named here rather than buried in the constructor's callback lambda so the order lifecycle can
    // be read as one path.
    void handle_report(const ExecutionReport& report);
    // One order's path from risk to the engine. It is separate from the loop so a future non-MM
    // executor can reuse the same risk, ledger and rejection handling without copying this body.
    void submit_order(StrategyOrder& order, uint64_t ts, const BboQuote* quote);
    // The per-order settlement shared by a venue report and a submission refusal: close the audit
    // entry, count the state transition, and charge the minimum-commission shortfall the order ended
    // with. Both paths reach the same ledger step, so a second one cannot forget the fee.
    void settle_order(const ExecutionReport& report);

    // Quote-placement statistics are a market-making concern, not part of generic order submission.
    void record_quote_observation(const StrategyOrder& order, const BboQuote& quote);

    // The bookkeeping every event path shares. `begin_event` advances the run clock and applies any
    // funding settlement that fell due; `advance_mid` records the new midpoint, starts the next quote
    // cycle, samples the marked account when --metrics asked for it and drains fills old enough to be
    // marked out. Keeping them here means the L1, L2-view and L2-trade paths cannot drift in the order
    // they do it.
    void begin_event(uint64_t ts);
    void advance_mid(const std::string& symbol, uint64_t ts, double mid);
    // The risk answer is a pure function of the fill accounting and the event clock; keeping the
    // projection here means a second order path cannot forget one of its four quantities.
    RiskContext make_risk_context(const BboQuote* quote, uint64_t ts) const;
    // The L1 path samples inventory at its own decision point; the L2 path does not, and adding it here
    // would change a reported number rather than move code.
    void record_inventory_sample();
    // The market's own prints, resolved on the same five-cycle horizon as our fills. This is an L2-path
    // measurement: the L1 replay has no per-print arrival to resolve.
    void record_market_prints();
    // Queue consumption is reported to the strategy once per view, as a delta since the previous view.
    void record_queue_activity();

    OrderLedger ledger_;
    Strategy& strategy_;
    // The loss latch's reduce-only mode (set once at construction time by the application).
    bool kill_switch_reduce_only_{false};
    IMatchingEngine& engine_;
    BookQueueState* book_queue_{nullptr};
    ShadowState* shadow_state_{nullptr};
    Portfolio& portfolio_;
    double tick_size_;
    // Keyed by the interned symbol id rather than by the name: this map is written once per event, and hashing a
    // thirteen character string for it was the largest single piece of the top-booking stage.
    std::unordered_map<SymbolId, BboQuote> latest_quotes_;
    std::string market_exchange_;
    std::atomic<uint64_t> next_order_id_{1};
    uint64_t submitted_orders_{0};
    uint64_t submitted_quantity_{0};
    uint64_t cancel_requests_{0};
    TimeInForce time_in_force_{TimeInForce::Gtc};
    bool time_in_force_override_{false};
    bool post_only_override_{false};
    uint64_t last_buy_queue_ahead_consumed_{0};
    uint64_t last_sell_queue_ahead_consumed_{0};
    uint64_t filtered_market_trades_{0};
    double close_out_cross_bps_{0.0};
    bool flatten_reduce_only_{false};
    std::function<void()> venue_pump_;
    int close_out_wait_ms_{1000};
    // The closing order's id and the venue's answer to it, so a refusal and an empty book can be told apart. Set around
    // the one submission the exit makes; `close_refused_` is raised by the report stream, which is what the wait reads.
    uint64_t close_order_id_{0};
    bool close_refused_{false};
    ExecutionQualityMetrics execution_quality_;
    // The in-session reduction slice's state: the boundary the run named, whether the position is above it now, when the
    // period opened, the marked net it opened at, and the USD the closed periods accrued (divided by the run's maker
    // notional once, at the end, so the bps figure shares [PNL]'s denominator).
    double inv_above_frac_{0.0};
    int64_t inv_above_cap_units_{0};
    bool above_cap_{false};
    uint64_t above_since_ts_{0};
    // The last event the sampler saw. `last_event_ts()` is not that: it is advanced by `begin_event`, which the
    // price-and-L2 paths call and a market-trade event does not, so a period that opened on a fill would be closed at an
    // earlier timestamp and lose its time (found by the slice's own test, 2026-11-30).
    uint64_t last_sample_ts_{0};
    double above_open_pnl_{0.0};
    double pnl_above_usd_{0.0};
    uint64_t quote_cycle_{0};
    // The pre-trade controls in one object, so the order path and the summary read the same counters and
    // the order of the checks is a property of the risk pipeline rather than of this loop.
    // One implementation of "close what this book is holding, at the touch, and price it": the end of the session
    // uses it and so does a latched kill switch, so a halt and a `--close-out` cannot disagree about what an exit
    // costs. Returns an empty summary when there is nothing to close.
    WindDownSummary send_close_order(uint64_t ts, bool deliver_at_end = false);

    // The in-session reduction slice's one sample: called at the end of every event, so the position it reads is the one
    // that event left. Cheap when the run did not ask (one comparison on a zero boundary).
    void record_inventory_above_cap(uint64_t ts);
    // The marked net, on [PNL]'s own definition -- called at a period's two edges and at the end, never per event. It
    // marks the books it has quotes for first: `advance_mid` marks only when the kill switch is armed, so an unmarked
    // portfolio values an open position at its entry and the slice would report realized drift for a carry.
    double marked_net_usd();

    // The pre-trade decision, the order sequence and the report fan-out live here; the pieces it borrows are above.
    RiskPipeline risk_pipeline_;
    double starting_cash_usd_{0.0};
    double unit_notional_usd_{0.0};
    // USD value of one price unit in one quantity unit, from the instrument: 1 unless the contract has a
    // multiplier, which is how a futures notional is five times its index price rather than equal to it.
    double multiplier_{1.0};
    uint64_t quantity_scale_{1};
    // The two schedule terms charged per order rather than per fill. See set_schedule_terms.
    double commission_per_unit_{0.0};
    double min_commission_per_order_{0.0};
    uint64_t strategy_position_mismatches_{0};
    double last_mid_{0.0};
    // When that midpoint was last set, in the venue's clock. A print is only scored against a reference that was
    // current: a depth input that stops while the trades continue leaves a midpoint that is frozen rather than
    // wrong, and the two cases are counted separately because they mean different things about the window.
    uint64_t last_mid_ts_{0};
    // The prints the L2 path scored against that midpoint, and the two ways they did not agree with it. The limits
    // start at the validator's own defaults -- a second of reference age and five basis points of distance -- and
    // `set_trade_reference_limits` replaces them from the run's config, which is what keeps one run from scoring its
    // data with one pair of thresholds and reporting it with another.
    TradeReferenceSummary trade_reference_;
    uint64_t max_reference_age_us_{1000 * 1000};
    double max_trade_deviation_bps_{5.0};
    bool use_abs_trade_deviation_{false};
    double max_trade_deviation_abs_{0.02};
    uint64_t max_trade_deviation_ticks_{3};
    double trade_reference_tick_{0.01};
    uint64_t inventory_samples_{0};
    // How much of the account's hard exposure cap the other books have already used, refreshed once per decision
    // cycle. Read by `make_risk_context`; zero unless `set_account_marks` gave the pipeline a way to see them.
    double account_other_exposure_usd_{0.0};
    std::function<std::unordered_map<std::string, double>()> account_marks_;
    // The clock a resumed session starts trading again at. Zero, the default, holds nothing.
    uint64_t hold_submissions_until_{0};
    // Set by `stop_submissions()`, which is the graceful stop's first half. False for every run that was not signalled.
    bool stop_submissions_{false};
    // What a latched kill switch closed and what that exit cost, in the same units `--close-out` reports: the halt is
    // the control doing something rather than only stopping, and the two numbers say what it did.
    uint64_t kill_switch_closed_quantity_{0};
    double kill_switch_close_bps_{0.0};

    // The run's own measurements: the funding series, and the markout of our fills and of the venue's
    // prints. Both are measured over the clock rather than per order, so they hold a queue of what is not
    // resolved yet and the horizon it is drained on.
    RunAccounting accounting_;
    // The state one of our own fills changes. Its inputs stay in Pipeline because they also configure
    // the engine and the report; the mutable state lives here.
    FillAccounting fill_accounting_;
    bool gate_diagnostics_{false};
    // Whether the equity series behind [PERFORMANCE] is being sampled, off unless --metrics asked for it.
    bool metrics_requested_{false};

    // What the taker measurements need about one order while it is alive: the price it decided at, what it
    // was sent to trade, and what it has filled so far. It is filled only while --metrics is on, so an
    // ordinary run allocates nothing and the map stays empty.
    struct MetricsOrder
    {
        Side side{Side::Unknown};
        double arrival_mid{0.0};
        double decision_usd{0.0};
        uint64_t ordered_quantity{0};
        uint64_t filled_quantity{0};
        double filled_usd{0.0};
        double fees_usd{0.0};
        uint64_t start_cycle{0};
        bool aggressive{false};
    };
    std::unordered_map<uint64_t, MetricsOrder> metrics_orders_;

    // One fill's taker measurements: the arrival slippage against the price its order decided at, and the
    // drift the [TAKER] horizons are resolved from. Both are no-ops unless --metrics asked for them.
    void record_taker_measurement(const ExecutionReport& report);
    // Hands an aggressive order's totals to the shortfall when its last report arrives, and forgets the order
    // either way. A quote we cancelled ourselves is not aggressive, because the flag comes from the time in
    // force the order was sent with: cancelling is declining a fill, not missing one.
    void close_metrics_order(const ExecutionReport& report);

    // Unwinds the pipeline's own bookkeeping for an order the engine refused. Nothing rests, so no report
    // will ever arrive for it, and the strategy is told what a venue would tell it rather than left quoting
    // around a level it is not in.
    void handle_rejected_order(const exchange::Order& exchange_order, const StrategyOrder& strategy_order,
                               uint64_t ts);
    // The clock of the event being processed. An order's own reports carry the order's timestamp, so a
    // trace that read report.ts would print a cancel at the moment the order was submitted and the
    // sequence would read backwards. The row has to be timed by the event that caused it.
    uint64_t current_ts_{0};
    StageProfiler* profiler_{nullptr};
};
