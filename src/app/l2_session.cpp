#include "app/l2_session.h"

#include <chrono>
#include <cmath>
#include <filesystem>

#include "app/halt_lock.h"
#include "lines/venue_auth.h"
#include "app/live_identity.h"
#include "app/reload_signal.h"
#include "app/schedule_sidecar.h"

#include <functional>
#include <unistd.h>
#include <algorithm>

#include <chrono>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>

#include "accounting/portfolio.h"
#include "app/app_config.h"
#include "app/close_out_controller.h"
#include "app/heartbeat.h"
#include "app/live_venue_driver.h"
#include "app/pipeline.h"
#include "app/replay_driver.h"
#include "app/tick_recorder.h"
#include "common/instrument_spec.h"
#include "common/market_event.h"
#include "common/termination.h"
#include "lines/live_venue.h"
#include "lines/order_gateway.h"
#include "lines/paper_broker.h"
#include "lines/recorded_venue.h"
#include "lines/reconciliation.h"
#include "market/funding_rate.h"
#include "exchange/book_queue.h"
#include "exchange/shadow_state.h"
#include "market/threaded_l2_replay.h"
#include "orderbook/l2_orderbook.h"
#include "strategy/strategy.h"
#include "utils/logger.h"

namespace
{
uint64_t steady_ms()
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}
}  // namespace

L2Session::L2Session(const AppConfig& cfg, const InstrumentSpec& instrument, Logger& logger,
                     L2OrderBook& book, std::ofstream& orders_out, std::ofstream& trades_out,
                     Strategy& strategy, IMatchingEngine& engine, LiveVenueDriver& live,
                     TickRecorder& recorder)
    : cfg_(cfg),
      instrument_(instrument),
      logger_(logger),
      book_(book),
      orders_out_(orders_out),
      trades_out_(trades_out),
      strategy_(strategy),
      engine_(engine),
      live_(live),
      recorder_(recorder),
      stage_profiler_(cfg.profile_sample_interval > 0 ? cfg.profile_sample_interval
                                                      : StageProfiler::kDefaultSampleInterval),
      feed_stage_profiler_(cfg.profile_sample_interval > 0 ? cfg.profile_sample_interval
                                                           : StageProfiler::kDefaultSampleInterval),
      profiler_(cfg.profile_sample_interval > 0 ? &stage_profiler_ : nullptr),
      split_profiler_(profiler_ != nullptr && cfg.feed_thread),
      feed_profiler_(split_profiler_ ? &feed_stage_profiler_ : profiler_)
{
    // A1: the market-data silence guard reads the configured timeout (15000 ms by default; 0 keeps it inert). The
    // replay path never calls it, so a replay is unchanged by the flag's default.
    stale_guard_ = StaleDataGuard(cfg_.stale_data_timeout_ms);
    if (cfg_.log_queue_book) book_queue_ = std::make_unique<BookQueueState>();
    // The shadow state is built for the V1 log columns and/or the default-off I1/I2/I3 policy, which reads its L1
    // sigma/rv15 and the displayed queue.  The order record's shape follows `--log-shadow-state` alone: the recorder
    // receives the pointer only when that flag is on, so a policy-only run keeps the 19- or 24-column record.
    if (cfg_.log_shadow_state || cfg_.target_notional_usd > 0.0 || cfg_.own_share_cap > 0.0 ||
        cfg_.delta0_spread || cfg_.l5_guard || cfg_.dyn_budget)
        shadow_state_ = std::make_unique<ShadowState>(
            cfg_.live_orders, instrument_.tick_size,
            instrument_.contract_size * static_cast<double>(instrument_.quantity_scale),
            ShadowState::Allocation::ProRata);
    strategy_.set_shadow_state(shadow_state_.get());
    strategy_.set_max_exposure_usd(cfg_.max_exposure_usd);
    // Phase 5a S3: the live identity comes from the unit's environment; a replay has no seat and no lock.
    seat_ = live_seat();
    state_dir_ = live_state_dir();
    schedule_text_ = cfg_.schedule;
    check_halted_lock();
    if (halted_)
    {
        // No schedule is required to halt: the strategy is put in Standby here, and the quote gate cancels what rests.
        strategy_.set_regime(RegimeMode::Standby, 0, 0, 0.0, 0.0);
    }
    // Phase 5a: the regime table the config validated; the session applies it at every view, in both the replay and
    // the live session, so a schedule's row reaches the strategy through one path.
    if (!cfg_.schedule.empty())
    {
        std::vector<ScheduleRow> rows;
        std::string schedule_error;
        if (!parse_schedule(cfg_.schedule, rows, schedule_error))
        {
            throw std::runtime_error(schedule_error);
        }
        schedule_ = RegimeSchedule(std::move(rows));
        // Phase 5a S5: the runtime state's schedule hash is the reader's own -- sha256 of the serialized rows, the number
        // `live_config.py --write-schedule` puts in the SIGHUP sidecar -- so the health comparison can tell a config the
        // engine has taken from a render it has not. At construction the flags carry the rendered config, which is that
        // same serialization; a hand-written flag whose text differs only in number spelling hashes differently, which is
        // the one case the health line will name (and it is not the seat-render path).
        schedule_hash_ = venue_auth::sha256_hex(schedule_text_);
    }
    // Phase 2 (lane B): the effective hot config the startup flags gave the strategy. Its canonical hash is what a
    // `--write-reload` of the same yaml matches (a no-op reload logs `status=nochange`), and what a v2 sidecar is
    // compared against for the changed-field diff.
    hot_config_ = effective_hot_config_from_app_config(cfg_);
    hot_config_.schedule = schedule_text_;
    hot_config_.schedule_rows = schedule_.empty() ? 0 : static_cast<int>(schedule_.rows().size());
    hot_config_.schedule_hash = schedule_hash_;
    hot_config_.config_hash = hot_config_hash(hot_config_);
}

L2Session::~L2Session() = default;

void L2Session::build_order_path()
{
    // A recorded order leg as the venue: the same seam as the live adapter, with the answers read from the file
    // `--record-orders` wrote and each one due on the clock it was recorded with. It replaces the in-process
    // matcher, which is the point -- the fills are the session's, not the book's.
    if (!cfg_.order_replay_path.empty())
        recorded_venue_ = std::make_unique<RecordedVenue>(to_abs_path(cfg_.order_replay_path) + "_orders.csv");
    IMatchingEngine* inner = &engine_;
    if (live_.enabled()) inner = live_.venue();
    else if (recorded_venue_) inner = recorded_venue_.get();
    // The paper broker wraps the venue rather than replacing it: the strategy, the book and the
    // accounting do not know it is there, and with no faults configured it forwards every call and every
    // report, which is what makes a run with it comparable to one without.
    if (cfg_.paper_broker)
    {
        broker_ = std::make_unique<PaperBroker>(
            *inner, BrokerFaults{.reject_every = cfg_.broker_reject_every,
                                 .partial_every = cfg_.broker_partial_every,
                                 .drop_every = cfg_.broker_drop_every,
                                 .outage_after = cfg_.broker_outage_after,
                                 .outage_holds = cfg_.broker_outage_holds});
    }
    IMatchingEngine* venue = broker_ ? static_cast<IMatchingEngine*>(broker_.get()) : inner;
    // The queries' answers share the socket with the reports, and a query can be asked before the pipeline exists (a
    // resume) or while a caller is inside its own walk (the gateway's timeout sweep). So the pump applies the three
    // query frames and leaves everything else queued, in order, for the drain the pipeline already performs: a fill
    // delivered at a query would otherwise be applied with no callback to book it.
    if (live_.enabled()) live_.install_query_pump();
    // The order leg's recording, innermost of the decorators on purpose: it records what the venue itself was
    // asked and what the venue itself answered. Outside the gateway it would record a retry as an order the venue
    // never received, and outside the broker it would miss the refusals the broker invents. Off unless asked for,
    // which is what every recorded run in the documents is.
    venue = recorder_.wrap_orders(*venue, book_queue_.get(),
                                  cfg_.log_shadow_state ? shadow_state_.get() : nullptr);
    // The gateway is the client's side of the order path, so it sits outside the broker: what it absorbs,
    // times out or re-sends is decided before the broker or the venue sees anything. With every knob at
    // zero it forwards every call and every report, and the run is the run without it.
    if (cfg_.order_gateway)
    {
        gateway_ = std::make_unique<OrderGateway>(
            *venue, GatewayConfig{.ack_timeout_us = cfg_.gateway_ack_timeout_us,
                                  .retry_on_timeout = cfg_.gateway_retry_on_timeout});
        venue = gateway_.get();
    }
    venue_ = venue;
}

void L2Session::open_portfolio(double starting_cash_usd)
{
    starting_cash_usd_ = starting_cash_usd;
    portfolio_ = std::make_unique<Portfolio>(instrument_.quantity_scale, starting_cash_usd,
                                             instrument_.unit_notional_usd, instrument_.multiplier);
}

Portfolio& L2Session::portfolio()
{
    return *portfolio_;
}

const Portfolio& L2Session::portfolio() const
{
    return *portfolio_;
}

void L2Session::adopt_start_position(int64_t q_units, double mark_px, double avg_px, uint64_t entry_ts, bool drain)
{
    if (!portfolio_)
        throw std::logic_error("adopt_start_position needs an open portfolio: open_portfolio(opening_equity) first");
    const std::string adopted_utc = runtime_utc_iso(static_cast<int64_t>(entry_ts));
    // The accounting basis (ROUND4 STATELESS_SSOT_START.md §4.5): the ledger opens on the venue equity read at
    // adoption, the carried position is booked at the adoption mark with entry_fees = 0 (its pre-adoption PnL and
    // funding are inside opening cash), and the strategy's entry basis is seeded at adoption. From here every fill
    // moves the account normally and the at-end recon is the accounting check.
    portfolio_->adopt_position(cfg_.symbol, q_units, mark_px, starting_cash_usd_, entry_ts);
    strategy_.adopt_position(q_units, mark_px, entry_ts);
    starting_position_mode_ = "venue-adopted";
    adopted_position_units_ = q_units;
    adoption_mark_ = mark_px;
    opening_equity_usd_ = starting_cash_usd_;
    adopted_at_utc_ = adopted_utc;
    pending_at_start_ = 0;
    adopted_drain_ = drain;
    if (drain)
    {
        // Over-bound under `adopt_over_cap: drain`: closing side only through the Phase 1 per-view clamp and pipeline
        // exits_only latch, held across every schedule row by apply_regime; never a market close, never a flip.
        strategy_.set_regime(RegimeMode::ReduceOnly, 0, 0, 0.0, 0.0);
        logger_.log("[DRAIN] source=position-adopt mode=drain q_units=", q_units,
                    " (closing side only, clamped, never flip; silent at flat until the operator clears the drain by "
                    "restarting)");
    }
    // Said out loud, exactly as `starting_cash=venue` says it: the at-start position comparison below is a tautology
    // by construction, and a reader who did not know that would read `ok` as a measurement it is not.
    logger_.log("[RECON] baseline position_units=", q_units, " source=venue-adopted at=start mark=", mark_px,
                " avg_px=", avg_px, " opening_equity_usd=", starting_cash_usd_,
                " entry_fees_attributed=0 pre_adoption_pnl=in_opening_equity (the at=start position comparison is "
                "therefore a tautology; at=end is the accounting check)");
    refresh_runtime_state();
}

void L2Session::resume_from_snapshot()
{
    // A resumed session puts the account back where the previous process left it and resolves every order that
    // snapshot listed against the venue, before this process quotes anything. The venue is asked rather than
    // believed: an order that filled while nobody was listening is exactly the state a snapshot cannot describe.
    if (!cfg_.snapshot_in_path.empty())
    {
        SessionSnapshot snapshot;
        std::string snapshot_error;
        if (!read_snapshot(to_abs_path(cfg_.snapshot_in_path), snapshot, snapshot_error))
            throw std::invalid_argument(snapshot_error);
        if (snapshot.books.size() != 1 || snapshot.books.front().symbol != instrument_.symbol)
        {
            throw std::invalid_argument("session snapshot is for " +
                                        (snapshot.books.empty() ? std::string("no book")
                                                                : snapshot.books.front().symbol) +
                                        ", not " + instrument_.symbol);
        }
        // A live resume asks the venue which orders it still holds before it resolves one, and refuses to start if
        // the venue will not answer: a recovery that assumed "none working" would leave every inherited order alive.
        if (live_.enabled() && !live_.venue()->refresh_pending())
            throw std::runtime_error(
                "--snapshot-in against a live venue needs the venue's pending-orders query: run the relay's order "
                "leg with --order-rest (a simulated venue has no list to ask)");
        for (const ResumeSummary& summary : resume_session(snapshot, *portfolio_, {{instrument_.symbol, venue_}}))
        {
            logger_.log("[RESUME] ", summary.to_log_string());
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
        resumed_ = std::move(snapshot);
    }
    // The venue's account against the ledger's opening balance, before anything is quoted. A fresh run opens at
    // `--starting-cash`; a resumed one opens at the snapshot, marked at the prices it recorded. Printing this at the
    // start rather than only at the end is the difference between a run that reports a wrong base after an hour and
    // one that says so in its first second.
    if (resumed_ && !resumed_->marks.empty()) portfolio_->mark_to_market(resumed_->marks);
    // A resumed session's strategy starts on the account's true position, not on a flat one. The schedule mode's
    // STANDBY hand-back does this for the continuous run (see apply_regime); a fresh-process window that resumed from a
    // snapshot -- or a live restart -- must do the same or its quotes price the wrong inventory. Measured 2026-12-07:
    // the equality's old evening window quoted one tick off the continuous run's first bid on a carried +2 contracts,
    // and every later quote drifted from it.
    if (resumed_)
    {
        const PortfolioPosition* carried = portfolio_->find_position(cfg_.symbol);
        strategy_.sync_position(carried != nullptr ? carried->quantity : 0);
    }
}

void L2Session::build_pipeline()
{
    pipeline_ = std::make_unique<Pipeline>(orders_out_, trades_out_, strategy_, *venue_, *portfolio_,
                                           instrument_.tick_size);
    // The order record's book-side queue columns, when the run asked for them: the pipeline forwards its own L2
    // views and market trades to the observer the recorder reads. Off, the pointer is null and no hook costs anything.
    pipeline_->set_book_queue(book_queue_.get());
    pipeline_->set_shadow_state(shadow_state_.get());
}

Pipeline& L2Session::pipeline()
{
    return *pipeline_;
}

const Pipeline& L2Session::pipeline() const
{
    return *pipeline_;
}

void L2Session::configure(const std::function<void(Pipeline&)>& apply_limits)
{
    // The prints are scored against the book's own midpoint, with the same two limits the feed's validator uses: a
    // run that changed them for the feed would otherwise measure its data with one pair of thresholds and report it
    // with another. The config is built here rather than beside the feed because the pipeline is created first and
    // both sides take their limits from it.
    validation_config_.validate_incremental_update_fields = !cfg_.fast_validation;
    // Binary outcome instruments are scored in probability space (absolute probability gap AND tick multiple);
    // the perp/legacy bps ruler cannot describe a one-cent move at 0.50, and near the tails it is unbounded.
    validation_config_.use_abs_trade_deviation = binary_outcome_exchange(instrument_.exchange);
    validation_config_.trade_price_tick = instrument_.tick_size;
    pipeline_->set_trade_reference_limits(validation_config_);
    if (resumed_)
    {
        // The id sequence continues where the snapshot stopped, because an id the venue has already seen is refused
        // as a duplicate, and nothing is sent before the snapshot's own moment: the market is rebuilt from the
        // file's first line, and the decisions are not repeated.
        pipeline_->set_next_order_id(resumed_->books.front().next_order_id);
        pipeline_->hold_submissions_until(resumed_->books.front().last_ts);
    }
    // The documented model is cash only and no margin, so the cash the run starts with is the
    // exposure ceiling the summary measures against, and --max-position decides whether it is
    // enforced. 0, the default, reports the ceiling without blocking anything. It is the same
    // number the ledger opened with, so `--starting-cash=venue` moves the ceiling with the account.
    pipeline_->set_collateral(starting_cash_usd_, instrument_.unit_notional_usd, instrument_.quantity_scale,
                              instrument_.multiplier);
    // Phase 3 (stateless Exchange-SSOT start): seed the pipeline's fill accounting with the adopted position now that
    // the scale/collateral are set, so the never-flip latch, the exposure/position gates, the peak-exposure report and
    // the close-out see the carried position rather than flat. A flat start leaves the accounting flat, unchanged.
    if (starting_position_mode_ == "venue-adopted")
        pipeline_->adopt_position(adopted_position_units_, adoption_mark_);
    pipeline_->set_close_out_cross_bps(cfg_.close_out_cross_bps);
    pipeline_->set_flatten_reduce_only(cfg_.flatten_reduce_only);
    pipeline_->set_inv_above_limit(cfg_.inventory_limit_override, cfg_.inv_above_frac);
    pipeline_->set_profiler(profiler_);
    apply_limits(*pipeline_);
    // The broker's own commission and its floor, which are the only schedule terms the fee model needs at order
    // level rather than per fill: the floor is charged when an order ends, because that is when the order's own
    // total is known.
    pipeline_->set_schedule_terms(instrument_.fee_per_share, instrument_.min_commission_per_order);
    // The adverse-selection gate needs the pipeline to measure what the venue's own prints were worth to a
    // passive fill, and it is the only way the strategy can know it: it never sees the midpoint after a fill.
    pipeline_->set_markout_cover(cfg_.markout_cover);
    // The [GATE] line is printed when the run asked for either decision-layer diagnostic, so a run that asks
    // for neither keeps the summary it had.
    pipeline_->set_gate_diagnostics(cfg_.markout_cover || cfg_.flatten_band > 0);
    // The equity series behind [PERFORMANCE], sampled where every path already advances the midpoint.
    // Off unless --metrics named it, so a run that does not ask prints the summary it always printed.
    pipeline_->set_metrics(cfg_.metrics);
    // Where the round trip between a quote and its cost is measured, for the runs that asked for a horizon
    // other than the default.
    pipeline_->set_markout_horizon(cfg_.markout_horizon);
    // The parent order is measured by the pipeline, not read back from the strategy: the [EXECUTION_ALGO]
    // line has to describe the order the run was given, whatever the schedule did with it.
    if (cfg_.has_parent)
        pipeline_->set_parent_order(cfg_.parent_side, cfg_.parent_quantity, cfg_.parent_horizon_us);
    // The funding history of the instrument being replayed, applied as the event clock passes each
    // settlement. Optional, and owned here because the pipeline only borrows it.
    if (!cfg_.funding_rates_path.empty())
    {
        funding_series_ = read_funding_rate_series(to_abs_path(cfg_.funding_rates_path), instrument_.symbol);
        if (funding_series_.empty())
            throw std::invalid_argument("no funding settlements for " + instrument_.symbol + " in " +
                                        cfg_.funding_rates_path);
        pipeline_->set_funding_rates(&funding_series_);
    }
}

void L2Session::start_heartbeat()
{
    // The live session's one periodic line: what the engine is doing, printed on the clock the consumer and the
    // idle hook already run on -- no thread, no timer. It is enabled by the mode fact this method already has
    // (`live`, i.e. `AppMode::WebSocket`), so a replay never reaches the formatting and its output is unchanged.
    // The values are read only when a beat is due, so the per-event cost is the submission-count comparison.
    heartbeat_ = std::make_unique<Heartbeat>(cfg_.mode == AppMode::WebSocket, steady_ms());
}

void L2Session::set_close_out(CloseOutController& close_out)
{
    close_out_ = &close_out;
}

namespace
{
const char* regime_name(RegimeMode mode)
{
    switch (mode)
    {
        case RegimeMode::Active:
            return "active";
        case RegimeMode::ReduceOnly:
            return "reduce_only";
        case RegimeMode::WindDown:
            return "wind_down";
        case RegimeMode::Standby:
            return "standby";
    }
    return "active";
}
}  // namespace

void L2Session::refresh_runtime_state()
{
    if (cfg_.runtime_json_path.empty())
        return;
    RuntimeState state;
    const bool scheduled = !schedule_.empty();
    // An adopted drain is a ReduceOnly hold even before the first scheduled apply (or with no schedule at all): the
    // runtime must say reduce_only so a health read sees the hold rather than an `active` seat that is not adding.
    state.regime = scheduled && regime_applied_ ? regime_name(regime_.mode)
                   : adopted_drain_                ? "reduce_only"
                                                   : "active";
    state.order_size = scheduled && regime_applied_ ? regime_.order_size : cfg_.order_size_override;
    state.inventory_limit = scheduled && regime_applied_
                                ? regime_.inventory_limit
                                : static_cast<uint64_t>(std::max<int64_t>(0, cfg_.inventory_limit_override));
    state.spread_ticks = scheduled && regime_applied_ ? regime_.spread_ticks : cfg_.base_spread_ticks;
    state.skew_bps = strategy_.as_skew_bps();
    state.position_units = strategy_.net_position();
    state.mid = last_view_mid_;
    if (scheduled)
    {
        state.schedule_rows = static_cast<int>(schedule_.rows().size());
        // The reader's sha256, never a local hash: a value the health tool cannot recompute is a check that always
        // reports a mismatch (measured live 2026-12-07 16:43Z, the NES first `schedule` start: the JSON carried
        // std::hash and `health_schedule.py` refused it as "a reload the engine has not taken").
        state.schedule_hash = schedule_hash_;
        if (last_event_ts_ > 0)
        {
            const int minute = static_cast<int>((last_event_ts_ / 60'000ULL) % 1440);
            const int next = schedule_.next_boundary_after(minute);
            if (next >= 0)
            {
                const uint64_t day_start = (last_event_ts_ / 86'400'000ULL) * 86'400'000ULL;
                state.next_boundary_utc = runtime_utc_iso(static_cast<int64_t>(day_start + next * 60'000ULL));
            }
        }
    }
    state.last_transition_utc = runtime_utc_iso(last_transition_ts_);
    state.last_event_utc_ms = static_cast<int64_t>(last_event_ts_);
    state.pid = static_cast<long>(::getpid());
    // The session's lock latch, not the pipeline's loss latch: after a restart that found the day's lock the seat
    // quotes nothing and the runtime must say halted even though this process never tripped the pipeline (2026-12-11 audit).
    state.halted = halted_;
    if (state.halted)
        state.regime = "halted";
    // P0.1: the #4 retreat's per-side arming counts travel with the same heartbeat as the regime and the position, so
    // the canary's read needs no journal parse and no inference from the order stream.
    const StrategyMetrics strategy_metrics = strategy_.metrics();
    state.depth_depletion_triggers_bid = strategy_metrics.depth_depletion_triggers_bid;
    state.depth_depletion_triggers_ask = strategy_metrics.depth_depletion_triggers_ask;
    // The two halt/skip counters the strategy owns, carried with the same beat: `jump_pauses` separates the jump
    // cooldown from the aggregate `risk_pause_count` (speed halt + jump cooldown), and `advance_skips` is the 40 s
    // advance debounce's own count. Both read 0 for a strategy that does not run those rules.
    state.jump_pauses = strategy_metrics.jump_pauses;
    state.advance_skips = strategy_metrics.advance_skips;
    // The adapter cap latch and the order-budget counters that explain it: the health tool and the guard read these
    // rather than inferring a spent cap from a refusal count that an adapter refusal never records (2026-12-18).
    const LiveVenue* live_venue = live_.enabled() ? live_.venue() : nullptr;
    state.adapter_cap = adapter_cap_latched_;
    state.orders_sent = live_venue != nullptr ? live_venue->counters().orders_sent : 0;
    state.max_orders = live_venue != nullptr ? live_venue->max_orders() : 0;
    state.refused_by_adapter = pipeline_ != nullptr ? pipeline_->refused_by_adapter() : 0;
    state.refused_delta = last_refused_delta_;
    // The adapter rate-bound refusals and the three configured windows the daily report's standby-close allowance reads:
    // the same facts `[HEARTBEAT]` carries, so a health read of the runtime file sees them between beats too.
    state.venue_rate_limited = live_venue != nullptr ? live_venue->counters().rate_limited : 0;
    state.venue_rate_limited_delta = last_venue_rate_limited_delta_;
    state.venue_orders_per_second = live_venue != nullptr ? live_venue->max_orders_per_second() : 0;
    state.risk_orders_per_second = cfg_.max_orders_per_second;
    state.risk_order_burst = cfg_.order_burst;
    state.risk_paused = strategy_.quote_state().risk_paused;
    state.kill_switch = pipeline_ != nullptr && pipeline_->kill_switch_triggered();
    // Phase 2 (V2 §2.2): the effective hot config and the reload audit travel with every runtime write, so a reload
    // that changed memory but not this file is a visible failure and verify/health never read a stale N0/stop.
    state.target_notional_usd = hot_config_.target_notional_usd;
    state.usd_cap_k = hot_config_.usd_cap_k;
    state.kill_switch_loss_usd = hot_config_.kill_switch_loss_usd;
    state.max_exposure_usd = hot_config_.max_exposure_usd;
    state.refresh_price_bps = hot_config_.refresh_price_bps;
    state.refresh_price_ticks = hot_config_.refresh_price_ticks;
    state.as_skew_bps = hot_config_.as_skew_bps;
    state.skew_limit = hot_config_.skew_limit;
    state.linear_skew_off = hot_config_.linear_skew_off;
    state.as_skew_steady = hot_config_.as_skew_steady;
    state.as_skew_vol_scale_ref_bps = hot_config_.as_skew_vol_scale_ref_bps;
    state.as_skew_inward_round = hot_config_.as_skew_inward_round;
    state.mode = hot_config_.mode;
    state.drain = drain_armed_;
    state.drain_reason = drain_reason_;
    state.config_hash = hot_config_.config_hash;
    state.config_version = config_version_;
    state.last_reload_utc = hot_config_.at;
    state.reload_refusals = reload_refusals_;
    // Phase 3 adoption markers: `flat`/zero on every run that did not adopt, else the adopted position, its accounting
    // basis and the start facts verify/health/report read.
    state.starting_position_mode = starting_position_mode_;
    state.adopted_position_units = adopted_position_units_;
    state.adoption_mark = adoption_mark_;
    state.opening_equity_usd = opening_equity_usd_;
    state.adopted_at_utc = adopted_at_utc_;
    state.pending_at_start = pending_at_start_;
    state.adopted_drain = adopted_drain_;
    std::string error;
    if (!write_runtime_state(cfg_.runtime_json_path, state, error))
        logger_.log("[RUNTIME] ", error);
}

namespace
{
int64_t wall_clock_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}
}  // namespace

namespace
{
std::string short_hash_text(const std::string& hash)
{
    return hash.empty() ? "-" : hash.substr(0, 12);
}
}  // namespace

double L2Session::instrument_ct_val() const
{
    const double contract_size = instrument_.contract_size > 0.0 ? instrument_.contract_size : 1.0;
    const double multiplier = instrument_.multiplier > 0.0 ? instrument_.multiplier : 1.0;
    return contract_size * multiplier;
}

double L2Session::instrument_units_per_contract() const
{
    const double contract_size = instrument_.contract_size > 0.0 ? instrument_.contract_size : 1.0;
    const double scale = instrument_.quantity_scale > 0 ? static_cast<double>(instrument_.quantity_scale) : 1.0;
    return contract_size * scale;
}

void L2Session::log_drain_armed(const std::string& reason)
{
    const int minute = static_cast<int>((wall_clock_ms() / 60'000) % 1440);
    const int l_max_ct = static_cast<int>(
        hot_config_l_max_ct(hot_config_, minute, last_view_mid_, instrument_ct_val(), instrument_units_per_contract()));
    logger_.log("[DRAIN] armed reason=", reason, " q=", strategy_.net_position(), " l_max_ct=", l_max_ct,
                " mode=", hot_config_.mode);
}

void L2Session::apply_drain_state(bool armed, const std::string& reason)
{
    const bool changed = armed != drain_armed_ || reason != drain_reason_;
    const std::string previous_reason = drain_reason_;
    drain_armed_ = armed;
    drain_reason_ = reason;
    if (!changed) return;
    // The strategy's latch is the source of the clamp and the pipeline's exits-only gate; keep the two in step.
    strategy_.set_drain(armed);
    if (armed)
        log_drain_armed(reason);
    else
        logger_.log("[DRAIN] cleared reason=", previous_reason);
}

void L2Session::update_drain_state()
{
    // A reload that lowered a cap or raised size armed drain at the safe point, before the strategy had seen a view
    // under the new config; hold that arm until one view has been processed, or a stale per-view state from the old
    // caps would immediately release it.
    if (drain_reload_pending_)
    {
        if (view_seq_ == drain_reload_view_seq_) return;
        drain_reload_pending_ = false;
    }
    const bool derived_over_cap = strategy_.over_cap();
    const bool derived_over_exposure = strategy_.over_exposure();
    const bool armed = explicit_drain_ || derived_over_cap || derived_over_exposure;
    std::string reason = "none";
    if (explicit_drain_)
        reason = "mode";
    else if (derived_over_exposure)
        reason = "over_exposure";
    else if (derived_over_cap)
        reason = "over_l_max";
    if (armed != drain_armed_ || reason != drain_reason_ || strategy_.drain_latched() != armed)
        apply_drain_state(armed, reason);
}

void L2Session::maybe_reload_config()
{
    if (!reload_requested())
        return;
    clear_reload_request();
    const std::string at_now = runtime_utc_iso(wall_clock_ms());
    if (seat_.empty())
    {
        logger_.log("[CONFIG_RELOAD] at=", at_now,
                    " status=refused reason=no-seat-identity (a replay carries no sidecar)");
        return;
    }
    const std::string path = (std::filesystem::path(state_dir_) / ("schedule-" + seat_ + ".txt")).string();
    ReloadSidecar sidecar;
    std::string error;
    if (!read_reload_sidecar(path, sidecar, error))
    {
        ++reload_refusals_;
        logger_.log("[CONFIG_RELOAD] at=", at_now, " status=refused reason=", error, " old=",
                    short_hash_text(hot_config_.config_hash), " new=-");
        refresh_runtime_state();
        return;
    }
    if (sidecar.version == 1)
    {
        // Legacy v1 schedule-only sidecar (the patrol and the legacy operator `--write-schedule` keep writing v1): the
        // pre-Phase-2 path and its log line, unchanged. The hot scalars do not move; the schedule identity in the
        // runtime JSON does, so health still reads the table the engine took.
        std::vector<ScheduleRow> parsed;
        if (!parse_schedule(sidecar.serialized, parsed, error))
        {
            ++reload_refusals_;
            logger_.log("[CONFIG_RELOAD] refused: ", error);
            refresh_runtime_state();
            return;
        }
        const std::string old_hash = schedule_hash_.empty() ? "-" : schedule_hash_;
        schedule_ = RegimeSchedule(std::move(parsed));
        schedule_text_ = sidecar.serialized;
        schedule_hash_ = sidecar.hash;
        hot_config_.schedule = schedule_text_;
        hot_config_.schedule_rows = static_cast<int>(schedule_.rows().size());
        hot_config_.schedule_hash = schedule_hash_;
        hot_config_.config_hash = hot_config_hash(hot_config_);
        config_version_ = 1;
        drain_reload_pending_ = true;
        drain_reload_view_seq_ = view_seq_;
        logger_.log("[CONFIG_RELOAD] old=", old_hash, " new=", sidecar.hash, " rows=", sidecar.rows);
        // `apply=now` is the control-plane patrol's degrade: the row in force must change at this tick, not at the next
        // boundary. The operator's sidecar has no `apply=` line, so a planned reload still waits for the boundary.
        if (sidecar.apply_now && !schedule_.empty() && last_view_valid_)
            apply_regime(static_cast<int64_t>(wall_clock_ms()), last_view_mid_, /*from_reload=*/true);
        refresh_runtime_state();
        return;
    }

    // --- v2 complete hot snapshot ---
    const EffectiveHotConfig& next = sidecar.hot;
    const std::string old_config_hash = hot_config_.config_hash;
    const std::string old_schedule_hash = schedule_hash_;
    // A strategy that cannot read the hot scalars must not be told a resize took effect: refuse rather than accept a
    // snapshot that would silently leave the old size quoting.
    if (!strategy_.supports_hot_config())
    {
        ++reload_refusals_;
        logger_.log("[CONFIG_RELOAD] at=", next.at, " status=refused reason=strategy-not-hot-reloadable source=",
                    next.source, " intent=", next.intent, " old=", short_hash_text(old_config_hash), " new=",
                    short_hash_text(next.config_hash));
        refresh_runtime_state();
        return;
    }
    const double ct_val = instrument_ct_val();
    const double upc = instrument_units_per_contract();
    const int minute = static_cast<int>((wall_clock_ms() / 60'000) % 1440);
    ReloadTransitionContext context;
    context.current = hot_config_;
    context.has_last_reload = last_reload_at_ms_ > 0;
    context.last_reload_at_ms = last_reload_at_ms_;
    context.mark = last_view_mid_;
    context.ct_val = ct_val;
    context.upc = upc;
    context.wall_usd = cfg_.venue_max_notional_usd;
    context.fallback_clip_units = cfg_.order_size_override;
    context.minute_of_day = minute;
    if (!validate_hot_transition(sidecar, context, error))
    {
        ++reload_refusals_;
        logger_.log("[CONFIG_RELOAD] at=", next.at, " status=refused reason=", error, " source=", next.source,
                    " intent=", next.intent, " old=", short_hash_text(old_config_hash), " new=",
                    short_hash_text(next.config_hash));
        refresh_runtime_state();
        return;
    }
    if (next.config_hash == hot_config_.config_hash)
    {
        // No effective change: advance the monotonic clock so a later stale sidecar cannot re-apply, log the nochange
        // form, and leave the runtime JSON as it was.
        last_reload_at_ms_ = next.at_ms;
        logger_.log("[CONFIG_RELOAD] at=", next.at, " status=nochange old=", short_hash_text(old_config_hash),
                    " new=", short_hash_text(next.config_hash), " rows=", next.schedule_rows, " owner_go=",
                    next.owner_go.empty() ? "-" : next.owner_go);
        return;
    }
    // Parse the new table before touching any state so a refusal never leaves a half-swapped config (the parser
    // already validated the tiling; this is the defensive second gate).
    std::vector<ScheduleRow> parsed;
    if (!parse_schedule(next.schedule, parsed, error))
    {
        ++reload_refusals_;
        logger_.log("[CONFIG_RELOAD] at=", next.at, " status=refused reason=bad-schedule source=", next.source,
                    " intent=", next.intent, " old=", short_hash_text(old_config_hash), " new=",
                    short_hash_text(next.config_hash));
        refresh_runtime_state();
        return;
    }
    // `--apply=boundary` keeps the row in force until the next boundary, but the handler swaps `schedule_` and
    // `schedule_hash_` now: if the new table changes the row in force at this minute, `health_schedule` would compare
    // the new table's current row against the old runtime regime and report a mismatch (and a guard alarm) for the
    // whole wait. A boundary reload may therefore only carry a table whose in-force row is identical in both (a
    // future-row change, or a scalar-only change with the table unchanged); a reload that changes the current row must
    // be `apply=now` (the default). The refusal keeps the old table and runtime.
    if (!sidecar.apply_now && !schedule_.empty())
    {
        const RegimeSchedule incoming(parsed);
        const RegimeState incoming_row = incoming.at(minute);
        const RegimeState current_row = schedule_.at(minute);
        const bool same_row = incoming_row.mode == current_row.mode && incoming_row.order_size == current_row.order_size &&
                              incoming_row.inventory_limit == current_row.inventory_limit &&
                              incoming_row.spread_ticks == current_row.spread_ticks &&
                              incoming_row.skew_bps == current_row.skew_bps;
        if (!same_row)
        {
            ++reload_refusals_;
            logger_.log("[CONFIG_RELOAD] at=", next.at,
                        " status=refused reason=boundary-would-change-in-force-row:use-apply-now source=", next.source,
                        " intent=", next.intent, " old=", short_hash_text(old_config_hash), " new=",
                        short_hash_text(next.config_hash));
            refresh_runtime_state();
            return;
        }
    }

    // Compute the drain the new config requires at the current view, then arm it BEFORE anything is swapped.
    const EffectiveHotConfig old_cfg = hot_config_;
    const int64_t q = strategy_.net_position();
    const double mark = last_view_valid_ ? last_view_mid_ : 0.0;
    bool over_cap = false;
    bool over_exposure = false;
    bool no_mark_arm = false;
    if (mark > 0.0)
    {
        const int l_max_ct = static_cast<int>(hot_config_l_max_ct(next, minute, mark, ct_val, upc));
        if (l_max_ct > 0)
            over_cap = std::abs(q) > static_cast<int64_t>(std::llround(static_cast<double>(l_max_ct) * upc));
        if (next.max_exposure_usd > 0.0 && q != 0 && upc > 0.0)
            over_exposure = (static_cast<double>(std::abs(q)) / upc) * mark * ct_val > next.max_exposure_usd;
    }
    else
    {
        // No valid mark yet: a change that lowers a cap or raises size is armed conservatively until the first view
        // computes L0_ct(P), so no pre-cap quote is emitted against the new config (V2 edge 19).
        auto l_max_usd_of = [](const EffectiveHotConfig& c)
        {
            return c.usd_cap_k > 0.0 && c.target_notional_usd > 0.0 ? c.usd_cap_k * c.target_notional_usd : 0.0;
        };
        const double old_l_max = l_max_usd_of(old_cfg);
        const double new_l_max = l_max_usd_of(next);
        const bool lowers_cap =
            (next.max_exposure_usd > 0.0 &&
             (old_cfg.max_exposure_usd <= 0.0 || next.max_exposure_usd < old_cfg.max_exposure_usd)) ||
            (old_l_max > 0.0 && new_l_max > 0.0 && new_l_max < old_l_max) ||
            (next.kill_switch_loss_usd > 0.0 &&
             (old_cfg.kill_switch_loss_usd <= 0.0 || next.kill_switch_loss_usd < old_cfg.kill_switch_loss_usd));
        if (lowers_cap || hot_config_is_upsize(old_cfg, next))
        {
            over_cap = true;
            no_mark_arm = true;
        }
    }
    const bool explicit_drain = next.mode == "drain";
    const bool derived_armed = over_cap || over_exposure;
    const bool armed = explicit_drain || derived_armed;
    std::string reason = "none";
    if (explicit_drain)
        reason = "mode";
    else if (over_exposure)
        reason = "over_exposure";
    else if (no_mark_arm)
        reason = "no_mark";
    else if (over_cap)
        reason = "over_l_max";
    const bool was_armed = drain_armed_;
    const std::string previous_reason = drain_reason_;

    // 1. arm the stricter gate first: from here to the next quote the adding side is shut, even though the strategy's
    //    per-view state still belongs to the old caps (arm-before-swap; one transaction).
    explicit_drain_ = explicit_drain;
    strategy_.set_drain(armed);
    drain_armed_ = armed;
    drain_reason_ = reason;
    drain_reload_pending_ = true;
    drain_reload_view_seq_ = view_seq_;

    // 2. swap the effective fields. The strategy's base skew is the snapshot's, except when the row in force names a
    //    non-zero skew: that row value is what the strategy has been quoting with, and the early-return in
    //    `apply_regime` would otherwise leave the base (0) in force on a resize. `apply_regime` re-applies the row
    //    when it changed (a row skew reset to 0 then clears the old skew).
    double effective_skew = next.as_skew_bps;
    if (regime_applied_)
    {
        double row_skew = regime_.skew_bps;
        if (sidecar.apply_now && !parsed.empty() && last_view_valid_)
        {
            const RegimeSchedule incoming(parsed);
            row_skew = incoming.at(minute).skew_bps;
        }
        if (row_skew > 0.0) effective_skew = row_skew;
    }
    StrategyHotConfig strategy_hot;
    strategy_hot.target_notional_usd = next.target_notional_usd;
    strategy_hot.usd_cap_k = next.usd_cap_k;
    strategy_hot.refresh_price_bps = next.refresh_price_bps;
    strategy_hot.refresh_price_ticks = next.refresh_price_ticks;
    strategy_hot.as_skew_bps = effective_skew;
    strategy_hot.skew_limit = next.skew_limit;
    strategy_hot.linear_skew_off = next.linear_skew_off;
    strategy_hot.as_skew_steady = next.as_skew_steady;
    strategy_hot.as_skew_vol_scale_ref_bps = next.as_skew_vol_scale_ref_bps;
    strategy_hot.as_skew_inward_round = next.as_skew_inward_round;
    strategy_hot.max_exposure_usd = next.max_exposure_usd;
    strategy_.set_hot_config(strategy_hot);
    pipeline_->set_hard_exposure_limit_usd(next.max_exposure_usd);
    pipeline_->set_kill_switch_loss_usd(next.kill_switch_loss_usd);
    schedule_ = RegimeSchedule(std::move(parsed));
    schedule_text_ = next.schedule;
    schedule_hash_ = next.schedule_hash;
    hot_config_ = next;
    config_version_ = 2;
    last_reload_at_ms_ = next.at_ms;

    // 3. apply the row in force at once when asked; a reload never closes out or settles (`from_reload=true`).
    if (sidecar.apply_now && !schedule_.empty() && last_view_valid_)
        apply_regime(static_cast<int64_t>(wall_clock_ms()), last_view_mid_, /*from_reload=*/true);

    // 4. the cut-over line, then the drain transition line, then the runtime JSON in the same transaction.
    const std::string changed = hot_config_changed_fields(old_cfg, next);
    const int l_max_for_log =
        mark > 0.0 ? static_cast<int>(hot_config_l_max_ct(next, minute, mark, ct_val, upc)) : 0;
    logger_.log("[CONFIG_RELOAD] at=", next.at, " status=applied source=", next.source, " intent=", next.intent,
                " apply=", sidecar.apply_now ? "now" : "boundary", " version=2 old=", short_hash_text(old_config_hash),
                " new=", short_hash_text(next.config_hash), " old_sched=", short_hash_text(old_schedule_hash),
                " new_sched=", short_hash_text(next.schedule_hash), " rows=", next.schedule_rows, " changed=",
                changed.empty() ? "-" : changed, " q=", strategy_.net_position(), " l_max_ct=", l_max_for_log,
                " wall_usd=", hot_canonical_decimal(cfg_.venue_max_notional_usd), " drain=", drain_armed_ ? "1" : "0",
                " drain_reason=", drain_reason_, " owner_go=", next.owner_go.empty() ? "-" : next.owner_go,
                " rollback_of=", next.intent == "rollback" ? short_hash_text(old_config_hash) : "-");
    if (armed && (!was_armed || reason != previous_reason))
        log_drain_armed(reason);
    else if (!armed && was_armed)
        logger_.log("[DRAIN] cleared reason=", previous_reason);
    refresh_runtime_state();
}

void L2Session::check_halted_lock()
{
    if (seat_.empty())
        return;
    const int64_t now = wall_clock_ms();
    const std::string path = halted_lock_path(state_dir_, seat_, now);
    if (halted_lock_present(path))
    {
        halted_ = true;
        kill_latch_seen_ = true;
        halted_day_ = static_cast<int>(now / 86'400'000LL);
        halted_lock_path_ = path;
        logger_.log("[HALTED] seat=", seat_, " lock=", path, " reason=the day's kill-switch lock stands; quoting nothing");
    }
}

void L2Session::trip_halted()
{
    if (halted_ || seat_.empty())
        return;
    // The reduce-only arm: the loss latch still refuses every adding order (the pipeline's exits_only gate), but the
    // strategy keeps a clamped closing side instead of the whole book going quiet. No halted lock is written: the seat
    // keeps running and the next day's latch expiry is the pipeline's own.
    if (cfg_.kill_switch_reduce_only)
    {
        strategy_.set_kill_mode(KillMode::ReduceOnly);
        logger_.log("[KILL] seat=", seat_, " mode=reduce_only: the opening side is silent, the closing side keeps quoting");
        return;
    }
    const int64_t now = wall_clock_ms();
    const std::string path = halted_lock_path(state_dir_, seat_, now);
    const std::string reason = "kill switch: loss_limit_usd=" + std::to_string(cfg_.kill_switch_loss_usd) +
                               " tripped at " + runtime_utc_iso(static_cast<int64_t>(last_view_.ts));
    std::string error;
    if (!write_halted_lock(path, reason, error))
    {
        logger_.log("[HALTED] ", error, " -- the latch stands in memory, the lock is not on disk");
    }
    halted_ = true;
    halted_day_ = static_cast<int>(now / 86'400'000LL);
    halted_lock_path_ = path;
    strategy_.set_regime(RegimeMode::Standby, 0, 0, 0.0, 0.0);
    logger_.log("[HALTED] seat=", seat_, " lock=", path, " reason=", reason);
}

void L2Session::clear_halted_state()
{
    if (seat_.empty())
        return;
    const std::string path = halted_lock_path_.empty()
                                 ? halted_lock_path(state_dir_, seat_, wall_clock_ms())
                                 : halted_lock_path_;
    std::string error;
    if (!::clear_halted_lock(path, error))
    {
        logger_.log("[HALTED] ", error);
        return;
    }
    halted_ = false;
    halted_day_ = -1;
    halted_lock_path_.clear();
    strategy_.set_kill_mode(KillMode::None);
    if (schedule_.empty())
    {
        // Without a schedule the day's first STANDBY is the day boundary itself: the seat goes back to its base quoting.
        strategy_.set_regime(RegimeMode::Active, 0, 0, 0.0, 0.0);
    }
    logger_.log("[HALTED_CLEARED] seat=", seat_, " lock=", path, " reason=the day's STANDBY");
}

void L2Session::flush_regime_boundary(uint64_t event_ts_ms)
{
    if (schedule_.empty() || !last_view_valid_)
    {
        return;
    }
    // The boundaries between the last processed view and this event, in order: a replay has no idle timer, so a
    // transition (and its cancels) otherwise waits for the next event and the active window's resting orders stay in
    // the book across the gap. The synthetic view is the last real book at the boundary's own timestamp.
    uint64_t last_day = (last_view_.ts / 86'400'000ULL) * 86'400'000ULL;
    const uint64_t event_day = (event_ts_ms / 86'400'000ULL) * 86'400'000ULL;
    double mid = 0.0;
    if (last_view_.top.bid_price > 0.0 && last_view_.top.ask_price > 0.0)
        mid = (last_view_.top.bid_price + last_view_.top.ask_price) / 2.0;
    // A1: while the stale-data guard is paused, a boundary into an ordinary ACTIVE row must not inject a synthetic
    // view. The strategy would quote from the last (stale) book; cancelling that quote only lets the next idle tick
    // repeat the same boundary and re-place it, so the resting quote is prevented at its source. Close-out,
    // reduce-only, wind-down and standby rows (and every boundary while data is fresh) keep the synthetic view: the
    // close-out and the closing-side behaviour are not the guard's to suppress.
    const auto active_row_at = [this](uint64_t ts_ms)
    {
        if (halted_ || adopted_drain_) return false;
        const int minute = static_cast<int>((ts_ms / 60'000ULL) % 1440);
        return schedule_.at(minute).mode == RegimeMode::Active;
    };
    int last_minute = static_cast<int>((last_view_.ts / 60'000ULL) % 1440);
    if (event_day > last_day)
    {
        // The midnight boundary is the next day's 00:00, which `next_boundary_after` cannot name inside a day.
        apply_regime(static_cast<int64_t>(event_day), mid);
        if (!(stale_guard_.paused() && active_row_at(event_day)))
        {
            L2MarketView synthetic = last_view_;
            synthetic.ts = event_day;
            pipeline_->process_l2_market_view(synthetic);
        }
        last_minute = 0;
        // The walk below is today's boundaries: without this, the first event after midnight re-applies *yesterday's*
        // rows in order and the last one wins (2026-12-11 engine audit).
        last_day = event_day;
    }
    while (true)
    {
        const int next = schedule_.next_boundary_after(last_minute);
        if (next < 0)
            break;
        const uint64_t boundary_ms = last_day + static_cast<uint64_t>(next) * 60'000ULL;
        if (boundary_ms > event_ts_ms)
            break;
        apply_regime(static_cast<int64_t>(boundary_ms), mid);
        last_minute = next;
        if (stale_guard_.paused() && active_row_at(boundary_ms)) continue;
        L2MarketView synthetic = last_view_;
        synthetic.ts = boundary_ms;
        pipeline_->process_l2_market_view(synthetic);
    }
}

void L2Session::apply_regime(int64_t ts_ms, double mid, bool from_reload)
{
    if (schedule_.empty())
    {
        return;
    }
    const int minute = static_cast<int>((ts_ms / 60'000) % 1440);
    const RegimeState row = schedule_.at(minute);
    // Phase 3 adopted drain: a position adopted over its bound under `adopt_over_cap: drain` is worked down closing-side
    // only, clamped, never flipped -- the Phase 1 per-view clamp and pipeline exits_only latch, held as a ReduceOnly
    // regime across every schedule row (STANDBY included), so the seat never resumes adding and never market-flattens on
    // a boundary; at flat it is silent until the operator clears the drain by restarting without it. Set only at an
    // adopted start whose bound failed under `drain`, cleared only by a restart. The true row still drives the HALTED
    // expiry above; `effective_row` is what the strategy and the boundary rules see.
    const RegimeState effective_row = adopted_drain_
                                          ? RegimeState{.mode = RegimeMode::ReduceOnly,
                                                        .order_size = row.order_size,
                                                        .inventory_limit = row.inventory_limit,
                                                        .spread_ticks = row.spread_ticks,
                                                        .skew_bps = row.skew_bps}
                                          : row;
    const int utc_day = static_cast<int>(ts_ms / 86'400'000LL);
    if (utc_day != last_utc_day_)
    {
        last_utc_day_ = utc_day;
        // The daily STANDBY is the lock's expiry: the day's first STANDBY row after the UTC day changed clears it.
        if (halted_ && row.mode == RegimeMode::Standby)
            clear_halted_state();
    }
    if (halted_)
    {
        // A halted seat reads the market and quotes nothing: the schedule is still resolved (for the log and the
        // runtime state), but the strategy stays in Standby until the lock is cleared.
        if (regime_.mode != RegimeMode::Standby || !regime_applied_)
        {
            strategy_.reset_view_state();
            strategy_.set_regime(RegimeMode::Standby, row.order_size, row.inventory_limit, row.spread_ticks,
                                 row.skew_bps);
            regime_ = row;
            regime_applied_ = true;
            refresh_runtime_state();
        }
        return;
    }
    if (regime_applied_ && effective_row.mode == regime_.mode && effective_row.order_size == regime_.order_size &&
        effective_row.inventory_limit == regime_.inventory_limit && effective_row.spread_ticks == regime_.spread_ticks &&
        effective_row.skew_bps == regime_.skew_bps)
    {
        return;
    }
    const double fair = strategy_.fair_price();
    const int64_t position = strategy_.net_position();
    // The two USD fields are position x a price difference, so the engine's quantity units must be converted the way
    // the portfolio values them: one underlying unit is `1 / quantity_scale` of the raw quantity and worth
    // `multiplier x price` (measured 2026-12-08: the un-scaled product was printed as basis_usd, -1.21e7 on a
    // -8-contract position, and read as a unit mix-up in the Phase B audit).
    const double position_scale =
        (instrument_.quantity_scale == 0 ? 1.0 : 1.0 / static_cast<double>(instrument_.quantity_scale)) *
        instrument_.multiplier;
    const double mtm = regime_applied_ ? position * (mid - segment_open_mid_) * position_scale : 0.0;
    logger_.log("[REGIME_TRANSITION] ts=", ts_ms, " from=", regime_name(regime_.mode), " to=",
                regime_name(effective_row.mode), " clip=", effective_row.order_size, " cap=", effective_row.inventory_limit,
                " spread_ticks=", effective_row.spread_ticks, " skew_bps=", effective_row.skew_bps, " position_units=", position,
                " mid=", mid, " mtm_usd=", mtm,
                " basis_usd=", fair > 0.0 ? position * (fair - mid) * position_scale : 0.0);
    // The old window mode starts each window in a fresh process, which is what the equality test defines. A regime
    // boundary into STANDBY (or out of it into ACTIVE) therefore resets the strategy's market-view state machine; the
    // position, the account and the order bookkeeping are not part of it. The initial application is a reset too: the
    // day starts with a fresh strategy in both modes. `--continuous-replay` (research-only, default off) makes an
    // internal boundary a pause instead: the first active window is still the cold session start, every later
    // standby<->active boundary carries the state, and only the feed-end close-out flattens. `regime_boundary_action`
    // is the one place that rule is written; the unit test pins it.
    const bool entering_standby = effective_row.mode == RegimeMode::Standby && regime_.mode != RegimeMode::Standby;
    const bool entering_active = effective_row.mode != RegimeMode::Standby && regime_.mode == RegimeMode::Standby;
    const RegimeBoundaryAction boundary = regime_boundary_action(
        cfg_.continuous_replay, !regime_applied_, entering_standby, entering_active, active_seen_);
    if (boundary.reset_view)
    {
        strategy_.reset_view_state();
    }
    // The adapter cap latch silences opening orders without altering the schedule: while latched, every row is handed
    // to the strategy as STANDBY (the maker pulls its resting quotes and builds no new one), while the STANDBY
    // close-out below still runs on its own boundary because reduce-only closes remain exempt from the session cap.
    const RegimeMode strategy_mode = adapter_cap_latched_ ? RegimeMode::Standby : effective_row.mode;
    strategy_.set_regime(strategy_mode, effective_row.order_size, effective_row.inventory_limit, effective_row.spread_ticks, effective_row.skew_bps);
    if (boundary.close_out && close_out_ != nullptr && close_out_on_boundary_requested(cfg_, from_reload))
    {
        // A window run's STANDBY boundary ends the session with the live unit's graceful stop: the close-out cancels
        // and flattens the residual at the last event's book, and the continuous day run's STANDBY boundary does the
        // same so the equality test compares one exit semantics rather than two. `--continuous-replay` keeps this
        // block off the internal boundaries -- there the segment boundary is a pause that carries the position -- and
        // leaves the flatten to the feed-end `--close-out`. The flatten's fills come through the pipeline, not the
        // strategy, hence the position hand-back; the carve's downgrade uses REDUCE_ONLY and no close-out.
        close_out_->close_out();
        // The replay's in-process venue has no cross liquidity for the flatten (the old window run ends the same way:
        // `no_liquidity=1` in its [WIND-DOWN]), so the residual is handed over by the settle, exactly as the old run's
        // end does. At the same last-event book the two sides book the same settle; without it the continuous day
        // carries the residual to 24:00 and the equality compares two settle times.
        close_out_->settle_residual();
        const PortfolioPosition* carried = portfolio_->find_position(cfg_.symbol);
        strategy_.sync_position(carried != nullptr ? carried->quantity : 0);
    }
    if (effective_row.mode != RegimeMode::Standby)
    {
        // A continuous run's later active windows resume the carried state; this flag is what tells the first active
        // window apart from them (and is set on the initial application too, so an active 00:00 start is a start).
        active_seen_ = true;
    }
    regime_ = effective_row;
    segment_open_mid_ = mid;
    last_transition_ts_ = ts_ms;
    regime_applied_ = true;
    refresh_runtime_state();
}

void L2Session::run(ReplayDriver& replay, ReplayPacing pacing)
{
    // The one consumer both delivery paths use. It runs on the calling thread either way, which is
    // what makes the threaded path comparable with the direct one rather than merely similar.
    const auto consume = [this](const MarketEvent& event)
    {
        // A1: the local receive moment of this market event, on the monotonic clock. It is the stale-data guard's
        // only clock -- the venue's timestamp is `last_event_ts_`, and the strategy's `max_quote_age` is a quote-refresh
        // age in market views -- and it is stamped before the venue drain below so the silence measures what the
        // socket delivered. A replay stamps it too; nothing on the replay path reads it (the guard is ws-only).
        stale_last_data_steady_ms_ = steady_ms();
        // A live venue's replies first, so a fill that arrived between this event and the last one is in the
        // account before the strategy's next decision reads it.
        live_.drain();
        // The graceful stop, on the thread that can see the venue: stop new orders, cancel what it still holds, and
        // end the session only once it answers zero. A feed that never ends (a live socket) is stopped from here
        // rather than waited out, and a replay that is signalled takes the same path -- nothing live, so `done` at
        // once. A live session also reaches it from the feed's idle tick; a replay never has one.
        close_out_->tick();
        // The recorded venue answers on the recorded clock: a report is released once the run's own clock is past
        // the time it was recorded at, which is why this is here rather than inside the venue.
        if (recorded_venue_) recorded_venue_->advance_to(market_event_timestamp(event));
        // With two profilers the feed's `start_event()` opens an event in its own instance, so this thread has to
        // open the one its brackets belong to. On the direct path the feed already did it and doing it twice
        // would commit two events per row.
        if (split_profiler_) profiler_->start_event();
        // The tap sits before the pipeline, so the file is what the feed delivered rather than
        // what the strategy did with it, and a run that dies inside the strategy still holds
        // everything that arrived before the failure.
        recorder_.record(event);
        std::visit(
            [this](const auto& value)
            {
                using Event = std::decay_t<decltype(value)>;
                // Every event kind, before any branch: the runtime state's clock fields are a statement about the feed
                // (a live session's normal depth event is an incremental batch, which does not touch `last_view_`).
                last_event_ts_ = value.ts;
                if constexpr (std::is_same_v<Event, MarketTrade>)
                {
                    // The transition fires on any event at or after the boundary, not only on the next depth view: the
                    // tape's trades in a depth gap would otherwise hit the active window's resting orders after the
                    // window's end (measured 2026-11-02: a 39 s gap let two 09:00:38 fills through). The flush first
                    // makes the boundary's transition and cancels happen at the boundary's own clock.
                    flush_regime_boundary(value.ts);
                    apply_regime(value.ts, last_view_mid_);
                    pipeline_->process_l2_market_trade(value);
                }
                else if constexpr (std::is_same_v<Event, MarketDepthSnapshot>)
                {
                    if (profiler_ != nullptr) profiler_->begin(Stage::BookApply);
                    book_.apply_snapshot(value);
                    if (profiler_ != nullptr) profiler_->end(Stage::BookApply);
                    if (profiler_ != nullptr) profiler_->begin(Stage::MarketView);
                    const auto view = book_.market_view(cfg_.depth_levels, cfg_.wall_gate_ms, cfg_.wall_gate_binary);
                    if (profiler_ != nullptr) profiler_->end(Stage::MarketView);
                    // The last *valid* midpoint, not the last one: a book whose side emptied is not a mark,
                    // and letting it overwrite a good price is what left a carried position unmarked at the
                    // end of a session.
                    // Both sides, like `Pipeline::process_l2_market_view`: one side emptied is not a mark, and the
                    // half-price it produces would stamp the end-of-run mark (2026-12-11 engine audit).
                    const bool two_sided = view.top.bid_price > 0.0 && view.top.ask_price > 0.0;
                    if (const double mid = (view.top.bid_price + view.top.ask_price) / 2.0; two_sided && mid > 0.0)
                        final_mid_ = mid;
                    last_view_mid_ = two_sided ? (view.top.bid_price + view.top.ask_price) / 2.0 : 0.0;
                    flush_regime_boundary(view.ts);
                    last_view_ = view;
                    last_view_valid_ = true;
                    ++view_seq_;
                    apply_regime(view.ts, last_view_mid_);
                    pipeline_->process_l2_market_view(view);
                }
                else if constexpr (std::is_same_v<Event, IncrementalBookBatch>)
                {
                    if (profiler_ != nullptr) profiler_->begin(Stage::BookApply);
                    book_.apply_incremental_batch(value);
                    if (profiler_ != nullptr) profiler_->end(Stage::BookApply);
                    if (profiler_ != nullptr) profiler_->begin(Stage::MarketView);
                    const auto view = book_.market_view(cfg_.depth_levels, cfg_.wall_gate_ms, cfg_.wall_gate_binary);
                    if (profiler_ != nullptr) profiler_->end(Stage::MarketView);
                    // Both sides, like the snapshot branch: an emptied side is not a mark (2026-12-11 engine audit).
                    const bool two_sided = view.top.bid_price > 0.0 && view.top.ask_price > 0.0;
                    if (const double mid = (view.top.bid_price + view.top.ask_price) / 2.0; two_sided && mid > 0.0)
                    {
                        final_mid_ = mid;
                        // The last valid midpoint, from the normal depth event too. This branch used to leave
                        // `last_view_mid_` on the last full snapshot, so a scheduled boundary or the runtime state
                        // JSON stamped a stale (or zero) mid into `[REGIME_TRANSITION]`'s mid, mtm and basis fields
                        // (the live WS feed's normal depth event is an incremental batch, measured 2026-12-08: the
                        // NES 21:00 boundary logged mid=0 and basis_usd=-1.21e7). The booked P&L was unaffected --
                        // its mark is `final_mid_`, which this branch already set.
                        last_view_mid_ = mid;
                    }
                    else
                    {
                        last_view_mid_ = 0.0;
                    }
                    // The live WS feed's normal depth event is this incremental batch, not a snapshot: without the
                    // schedule apply here the live FSM waits for a trade, so a quiet tape leaves a boundary's
                    // transition/close-out and a patrol `apply=now` degradation until the next trade (measured
                    // 2026-12-11). The replay keeps its own timeline: this branch runs only in the live mode.
                    if (cfg_.mode == AppMode::WebSocket)
                    {
                        flush_regime_boundary(value.ts);
                        last_view_ = view;
                        last_view_valid_ = true;
                        ++view_seq_;
                        apply_regime(value.ts, last_view_mid_);
                    }
                    pipeline_->process_l2_market_view(view);
                }
            },
            event);
        // After the event's own effects, so the counters and the working set the beat reads are the ones
        // this event left rather than the ones before it. A replay returns at the enabled check above.
        heartbeat_tick(true);
    };

    // Either the direct path or the thread-and-ring one, built from the same readers and the same
    // consumer, so the only thing a reader should be able to tell apart is the [LATENCY] line.
    const std::size_t hand_off_capacity =
        cfg_.ring_capacity == 0 ? ThreadedReplayFeed::kDefaultRingCapacity : cfg_.ring_capacity;
    if (cfg_.feed_thread)
    {
        if (cfg_.mode == AppMode::WebSocket)
            threaded_feed_ = std::make_unique<ThreadedReplayFeed>(
                live_.take_events(), consume, pacing, validation_config_, hand_off_capacity);
        else
            threaded_feed_ = std::make_unique<ThreadedReplayFeed>(
                replay.make_trade_reader(), replay.make_depth_reader(), consume, pacing, validation_config_,
                hand_off_capacity);
    }
    else if (cfg_.mode == AppMode::WebSocket)
    {
        feed_ = std::make_unique<L2ReplayFeed>(live_.take_events(), consume, pacing,
                                               validation_config_);
    }
    else
    {
        feed_ = std::make_unique<L2ReplayFeed>(replay.make_trade_reader(), replay.make_depth_reader(),
                                               consume, pacing, validation_config_);
    }
    if (threaded_feed_)
    {
        threaded_feed_->set_profiler(feed_profiler_);
        // A live session's own clock, on the consumer thread: a quiet market must not be able to postpone a stop. A
        // replay never has one, so the blocking read and every recorded number stay exactly as they were. The
        // heartbeat rides the same tick, because a quiet market is exactly the window it has to describe.
        if (cfg_.mode == AppMode::WebSocket)
            threaded_feed_->set_idle_hook(
                [this] { live_.drain(); close_out_->tick(); heartbeat_tick(false); }, 100'000);
        threaded_feed_->run();
    }
    else
    {
        feed_->set_profiler(profiler_);
        if (cfg_.mode == AppMode::WebSocket)
            feed_->set_idle_hook(
                [this] { live_.drain(); close_out_->tick(); heartbeat_tick(false); }, 100'000);
        feed_->run();
    }
    // The venue's fills do not stop when the feed does. A quote cancelled at the last moment can fill at the venue a
    // few milliseconds later, and that report is still queued on the order leg: the demo's session ended short 0.44
    // contracts with the engine believing it was flat, so the close never ran. Drain until the venue is quiet -- bounded,
    // because a venue that keeps talking must not hold the run open -- and then price the end against what is booked.
    live_.drain_until_quiet();
    const PacingSummary& pacing_summary =
        threaded_feed_ ? threaded_feed_->pacing_summary() : feed_->pacing_summary();
    const MarketDataValidationSummary& validation =
        threaded_feed_ ? threaded_feed_->validation_summary() : feed_->validation_summary();
    validation_summary_ = validation;
    // A depth input that delivered no depth is not a run that chose not to trade: it is a measurement of nothing, and
    // every number below would be a zero that reads like a result. The file is required in this mode, so an empty or
    // header-only one is an error. A live session is exempt, because "nothing yet" is a state a socket can be in.
    replay.check_depth_delivered(validation);
    if (pacing.enabled) logger_.log("[LIVE] ", pacing_summary.to_log_string());
    if (threaded_feed_)
        logger_.log("[LATENCY] ", threaded_feed_->latency_summary().to_log_string());
    recorder_.flush_and_log(logger_);
    if (recorded_venue_)
    {
        // Whatever is still held is released before [WIND-DOWN] and [PNL], so the account is what the session left
        // it as. `flushed` in the line says the market data ended before the recording did.
        recorded_venue_->flush();
        logger_.log("[ORDER-REPLAY] path=", recorded_venue_->path(), " ",
                    recorded_venue_->counters().to_log_string());
    }
}

const MarketDataValidationSummary& L2Session::validation_summary() const
{
    return validation_summary_;
}

double L2Session::final_mid() const
{
    return final_mid_;
}

void L2Session::check_adapter_cap()
{
    // The adapter's own session budget is the fact; the pipeline reads it through whatever decorator wraps the live
    // venue (the order recorder is the outer layer on every live profile), so a latch cannot be hidden by recording.
    if (adapter_cap_latched_) return;
    if (!live_.enabled() || live_.venue() == nullptr || pipeline_ == nullptr) return;
    if (pipeline_->session_cap_reached()) trip_adapter_cap();
}

void L2Session::trip_adapter_cap()
{
    if (adapter_cap_latched_) return;
    adapter_cap_latched_ = true;
    const LiveVenue* venue = live_.enabled() ? live_.venue() : nullptr;
    const std::uint64_t orders_sent = venue != nullptr ? venue->counters().orders_sent : 0;
    const std::uint64_t max_orders = venue != nullptr ? venue->max_orders() : 0;
    // The same gate the schedule's STANDBY uses: the maker builds no new quotes and its next view pulls the resting
    // ones through the normal cancel path. No close-out, no HALTED lock and no exit are taken here: the position is
    // held, the schedule's own STANDBY close-out still runs when that boundary arrives (a reduce-only close is exempt
    // from the cap), and the operator recovers by raising the cap and restarting the process.
    strategy_.set_regime(RegimeMode::Standby, 0, 0, 0.0, 0.0);
    logger_.log("[ADAPTER_CAP] seat=", seat_, " orders_sent=", orders_sent, " max_orders=", max_orders,
                " refused_by_adapter=", pipeline_->refused_by_adapter(), " position=", strategy_.net_position(),
                " reason=the adapter's local session order cap is exhausted; opening orders stopped, position held");
    refresh_runtime_state();
}

void L2Session::heartbeat_tick(bool market_event)
{
    // Phase 5a S1: a scheduled live session applies a regime boundary at its own clock. The event path applies it on a
    // trade or a depth snapshot, and a quiet book can leave the next one far away while the old row's resting orders stay
    // exposed (the 2026-11-02 39 s depth gap let two fills through). The live feed ticks this session every 100 ms when
    // idle (`set_idle_hook`), so that tick is the clock; a replay never takes this branch, because its equality is
    // defined by the event timeline and a wall-clock flush would move every number.
    if (cfg_.mode == AppMode::WebSocket && !schedule_.empty() && last_view_valid_)
        flush_regime_boundary(static_cast<uint64_t>(wall_clock_ms()));
    // A finished session gets no more lines: the stop's own `[SHUTDOWN]` line is the end of the log, and the reload
    // must never run inside the shutdown machine.
    if (close_out_ == nullptr || close_out_->finished()) return;
    // A1 (owner pre-authorized 2027-01-01 02:30 HKT): the stale-data guard. It runs only on a live WebSocket session
    // with a positive timeout, on the consumer thread that owns the cancel path, and after the stop machine above --
    // a finished or requested stop, the close-out, the kill latch and adoption are never raced. A market event is the
    // guard's data clock (the local receive moment stamped by the consumer, not the venue's timestamp); an idle tick
    // is its silence clock. The first idle tick at or past the timeout cancels every currently working order once --
    // a resting reduce-only quote included, because the ledger's working set carries no reduce-only flag and a stale
    // quote is pulled before it can be classified (the accepted caveat; a close-out/kill/stop order that appears
    // during the pause is not re-cancelled below) -- and pauses. While paused the ordinary active-state re-cancel only
    // pulls an order that appears during the pause, and logs only when it actually sent a cancel. The next market
    // event clears the pause; the cancelled orders left the strategy's working set empty, so the first real view after
    // recovery re-quotes (`quote_active` builds both sides when `open_orders_` is empty).
    if (cfg_.mode == AppMode::WebSocket && cfg_.stale_data_timeout_ms > 0 && !termination::requested())
    {
        const uint64_t stale_now =
            market_event && stale_last_data_steady_ms_ > 0 ? stale_last_data_steady_ms_ : steady_ms();
        // The while-paused re-cancel is allowed only in the ordinary active quoting state: a kill latch, a stop in
        // its close-out phase (`submissions_stopped`; the stop machine owns the cancels), a HALTED latch, an
        // adopted-drain hold or a closing-only regime (reduce_only/wind_down/standby) all mean the working set
        // belongs to risk reduction or the close-out and must be left alone.
        const bool effective_active =
            !halted_ && !adopted_drain_ &&
            (schedule_.empty() || (regime_applied_ && regime_.mode == RegimeMode::Active));
        const bool stale_re_cancel_safe =
            !pipeline_->kill_switch_triggered() && !pipeline_->submissions_stopped() && effective_active;
        if (market_event)
        {
            const uint64_t gap = stale_guard_.gap_ms(stale_now);
            const uint64_t paused_for = stale_guard_.paused_ms(stale_now);
            if (stale_guard_.on_event(stale_now) == StaleDataAction::Recovered)
                logger_.log("[STALE_DATA] event=recovered gap_ms=", gap, " paused_ms=", paused_for);
        }
        else if (stale_guard_.on_idle_tick(stale_now) == StaleDataAction::Trigger)
        {
            const uint64_t gap = stale_guard_.gap_ms(stale_now);
            const std::vector<uint64_t> ids = pipeline_->working_order_ids();
            const std::size_t working_before = ids.size();
            const std::size_t cancelled = pipeline_->cancel_orders(ids);
            logger_.log("[STALE_DATA] event=trigger gap_ms=", gap, " timeout_ms=", cfg_.stale_data_timeout_ms,
                        " working_before=", working_before, " cancelled=", cancelled);
        }
        else if (stale_guard_.paused() && stale_re_cancel_safe)
        {
            // A synthetic boundary view or a late submission during the pause must not leave a resting quote. Only
            // an actually-sent cancel is logged, so an already-pending cancel does not repeat the line every 100 ms.
            const std::vector<uint64_t> ids = pipeline_->working_order_ids();
            if (!ids.empty())
            {
                const std::size_t working_before = ids.size();
                const std::size_t cancelled = pipeline_->cancel_orders(ids);
                if (cancelled > 0)
                    logger_.log("[STALE_DATA] event=re-cancel gap_ms=", stale_guard_.gap_ms(stale_now),
                                " working_before=", working_before, " cancelled=", cancelled);
            }
        }
    }
    // Phase 2 (lane B): the SIGHUP reload runs at this safe point -- after the event's effects (or on the idle tick)
    // and before the heartbeat-enabled early return, so a seat with the heartbeat off still takes a reload. The drain
    // state is then re-evaluated from the strategy's per-view state (held until a view under the new caps when the
    // reload armed it). A replay never reaches this line: its heartbeat is disabled and `seat_` is empty.
    const int64_t wall_now = wall_clock_ms();
    if (!seat_.empty() || reload_requested()) maybe_reload_config();
    // A replay has no seat and keeps Phase 1's per-view `exits_only` behaviour exactly (no [DRAIN] lines, P1 parity);
    // the session-level drain state, like the reload itself, is a seat fact.
    if (!seat_.empty()) update_drain_state();
    if (!heartbeat_ || !heartbeat_->enabled()) return;
    if (market_event) market_event_seen_ = true;
    const uint64_t now = steady_ms();
    // The quote's age is the last order that actually reached the wire: the adapter refuses a cap-exhausted order
    // before sending it, so the pipeline's submission count used to age a session that was refusing everything
    // (2026-12-18). A simulated ws run without a live venue keeps the submission count as its only fact.
    const LiveVenue* venue = live_.enabled() ? live_.venue() : nullptr;
    const std::uint64_t orders_sent_now =
        venue != nullptr ? venue->counters().orders_sent : pipeline_->submitted_orders();
    heartbeat_->observe_quote(now, orders_sent_now);
    // The trip and the expiry run every tick, not only on the 60 s beat: a kill must write its lock at once (a crash
    // inside the beat lost it, 2026-12-11 audit), and the expiry compares *wall-clock* days -- the old `now` was
    // `steady_ms`, uptime days, against a wall-clock day, so it could never expire. The adapter cap latch runs on the
    // same tick so the next view cannot build a quote against a spent budget.
    if (halted_ && halted_day_ >= 0 && static_cast<int>(wall_now / 86'400'000LL) > halted_day_)
    {
        // The lock's own expiry, for a seat with no schedule: the UTC midnight after the lock's day clears it.
        clear_halted_state();
    }
    if (pipeline_->kill_switch_triggered() && !kill_latch_seen_)
    {
        kill_latch_seen_ = true;
        trip_halted();
    }
    check_adapter_cap();
    if (!heartbeat_->due(now)) return;
    const Strategy::QuoteState quote = strategy_.quote_state();
    const StrategyMetrics metrics = strategy_.metrics();
    HeartbeatTick tick;
    tick.market_event_seen = market_event_seen_;
    tick.risk_paused = quote.risk_paused;
    // The refusal delta is the storm signal and the runtime state's `refused_delta`; compute it before the runtime
    // write so both carry the same beat.
    const std::uint64_t refused_now = pipeline_->refused_by_adapter();
    const std::uint64_t refused_delta =
        refused_now >= last_refused_by_adapter_ ? refused_now - last_refused_by_adapter_ : refused_now;
    last_refused_by_adapter_ = refused_now;
    last_refused_delta_ = refused_delta;
    tick.refused_by_adapter = refused_now;
    tick.refused_delta = refused_delta;
    // The rate-bound subset of those refusals: monotonic per process, with the same reset-safe delta shape as
    // `refused_delta`. A scheduled standby close has no process-end `[VENUE]` line, so its `[HEARTBEAT]` tail is what
    // the daily report stamps `adapter_rate_limited` from; the cumulative counter is the same one `[VENUE]` prints.
    const std::uint64_t venue_rate_now = venue != nullptr ? venue->counters().rate_limited : 0;
    const std::uint64_t venue_rate_delta =
        venue_rate_now >= last_venue_rate_limited_ ? venue_rate_now - last_venue_rate_limited_ : venue_rate_now;
    last_venue_rate_limited_ = venue_rate_now;
    last_venue_rate_limited_delta_ = venue_rate_delta;
    tick.venue_rate_limited = venue_rate_now;
    tick.venue_rate_limited_delta = venue_rate_delta;
    tick.venue_orders_per_second = venue != nullptr ? venue->max_orders_per_second() : 0;
    tick.risk_orders_per_second = cfg_.max_orders_per_second;
    tick.risk_order_burst = cfg_.order_burst;
    tick.kill_switch = pipeline_->kill_switch_triggered();
    tick.blocked = tick.kill_switch;
    tick.halted = halted_;
    tick.adapter_cap = adapter_cap_latched_;
    tick.orders_sent = orders_sent_now;
    tick.max_orders = venue != nullptr ? venue->max_orders() : 0;
    tick.regime = (cfg_.mode == AppMode::WebSocket && !schedule_.empty() && regime_applied_)
                      ? regime_name(regime_.mode)
                      : (halted_ ? "halted" : "active");
    refresh_runtime_state();
    tick.pending_cancel_orders = quote.pending_cancel_orders;
    tick.risk_pause_count = metrics.risk_pause_count;
    tick.fill_count = metrics.fill_count;
    tick.position = strategy_.net_position();
    logger_.log(heartbeat_->beat(now, tick));
}

void L2Session::log_summary()
{
    logger_.log(pipeline_->summary().to_log_string());
}

void L2Session::log_exposure()
{
    logger_.log("[EXPOSURE] ", pipeline_->exposure().to_log_string());
}

void L2Session::write_session_snapshot()
{
    // The session as this run leaves it, for a process that has to take over. Written last, after the account's
    // final mark, so a snapshot and the summary above describe the same moment.
    if (!cfg_.snapshot_out_path.empty())
    {
        const SessionSnapshot snapshot = capture_session(*pipeline_, *portfolio_, instrument_.symbol);
        std::string snapshot_error;
        if (!::write_snapshot(to_abs_path(cfg_.snapshot_out_path), snapshot, snapshot_error))
            throw std::invalid_argument(snapshot_error);
        const SessionBook& book = snapshot.books.front();
        logger_.log("[SNAPSHOT] path=", to_abs_path(cfg_.snapshot_out_path), " symbol=", book.symbol,
                    " last_ts=", book.last_ts, " orders=", book.working_orders.size(),
                    " legs=", snapshot.account.positions.size(), " cash_usd=", snapshot.account.cash);
    }
}

void L2Session::log_gateway_broker()
{
    if (gateway_ != nullptr)
    {
        // The client's own account of the order path: what it sent, what it absorbed as a retry, and
        // what it never heard back about. Logged before the broker's line because it is the earlier
        // layer, and a timeout here is the reason the broker below may see a second copy.
        logger_.log("[GATEWAY] ", gateway_->summary().to_log_string());
    }
    if (broker_ != nullptr)
    {
        // The broker's own counts, then the two accounts compared: the statement is built from the
        // reports the venue sent and the portfolio from the reports the strategy received, so a fill the
        // strategy never heard about appears here as a disagreement between them.
        logger_.log("[BROKER] ", broker_->summary().to_log_string());
        logger_.log("[RECON] ", reconcile_positions(broker_->statement(), *portfolio_).to_log_string());
    }
}

void L2Session::log_profiler_report()
{
    if (profiler_ == nullptr) return;
    // Written straight to stdout rather than through the logger, because --no-output
    // disables the logger and that is the recommended combination for profiling.
    //
    // On the threaded path each thread has its own instance and reports only the stages it brackets, so the two
    // blocks are labelled and the ones a thread never sees print as zero samples. Read them as a split of one
    // event, not as two events: the feed's `read+parse` and the consumer's stages add up to the same work the
    // direct path measures in one block.
    if (split_profiler_)
        std::cout << "[PROFILE] thread=feed  (read+parse, validate)\n";
    std::cout << (split_profiler_ ? feed_profiler_->report() : profiler_->report()) << std::flush;
    if (split_profiler_)
    {
        std::cout << "[PROFILE] thread=consumer  (book-apply, market-view, top-booking, engine,"
                     " queue-acct, strategy)\n";
        std::cout << profiler_->report() << std::flush;
    }
}
