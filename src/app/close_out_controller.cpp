#include "app/close_out_controller.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <thread>

#include "accounting/portfolio.h"
#include "app/app_config.h"
#include "app/live_venue_driver.h"
#include "app/pipeline.h"
#include "app/tick_recorder.h"
#include "common/termination.h"
#include "lines/live_venue.h"
#include "lines/reconciliation.h"
#include "utils/logger.h"

bool close_out_on_stop_requested(const AppConfig& cfg, bool live_enabled)
{
    return live_enabled ? cfg.close_out_on_stop : cfg.close_out;
}

bool close_out_on_boundary_requested(const AppConfig& cfg, bool from_reload)
{
    return !from_reload && cfg.close_out && cfg.close_out_on_boundary;
}

namespace
{
constexpr auto kShutdownTick = std::chrono::milliseconds(50);

uint64_t steady_ms()
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}
}  // namespace

CloseOutController::CloseOutController(const AppConfig& cfg, Logger& logger, Pipeline& pipeline,
                                       Portfolio& portfolio, LiveVenueDriver* live,
                                       TickRecorder& recorder, bool live_enabled)
    : cfg_(cfg),
      logger_(logger),
      pipeline_(pipeline),
      portfolio_(portfolio),
      live_(live),
      live_enabled_(live_enabled),
      recorder_(recorder)
{
}

void CloseOutController::tick()
{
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
    if (!termination::requested() || shutdown_.finished()) return;
    while (true)
    {
        // The venue's answers are applied on this thread, so they are applied before the next decision about what is
        // still working: a fill that arrived between two ticks is a position, not an order left to cancel.
        if (live_ != nullptr && live_->enabled()) live_->drain();
        pipeline_.stop_submissions();
        if (!shutdown_flushed_)
        {
            // The first tick of a graceful stop, and the first thing it does is put the record on disk: the steps
            // below talk to a venue that may never answer, and the unit's `TimeoutStopSec` is the hard end of the
            // process. A stop that runs into that deadline takes everything still in the writer's buffer with it --
            // measured 2026-11-30, when the NES seat's stop passed 25 s and the SIGKILL left a 0-byte record. The
            // line also gives a kill a place to be read against, the same way `[START] step=` gives a start one.
            shutdown_flushed_ = true;
            // The hard escape hatch the unit's TimeoutStopSec cannot give us: a venue call inside this machine can
            // block past every deadline, and a SIGKILL then leaves no ending line at all (measured 2026-12-01,
            // twice: 25 s, no `step=` after `step=record`). The record is on disk already, so a clean exit after the
            // budget leaves one pending order for the next session's startup path to cancel -- the lesser failure.
            // The line it prints is forced, and says so: the venue's side of an at=end comparison is `n/a` because
            // a watchdog that fires is a stop in which the venue was never heard from, and printing the last answer
            // it gave as if it were current is exactly what `status=unknown` exists to prevent. The ledger's side is
            // captured here, on the thread that owns the portfolio, and carried by value.
            std::string forced_recon;
            if (live_ != nullptr && live_->enabled())
            {
                const PortfolioMetrics stopping = portfolio_.metrics();
                const std::optional<double> stopped_equity =
                    stopping.marks_complete ? std::optional<double>(stopping.equity) : std::nullopt;
                const auto* stopped_held = portfolio_.find_position(cfg_.symbol);
                const std::optional<std::int64_t> stopped_position =
                    stopped_held != nullptr ? std::optional<std::int64_t>(stopped_held->quantity)
                                            : std::optional<std::int64_t>(0);
                const double stopped_tolerance =
                    stopped_equity ? std::max(0.05, 0.0001 * std::abs(*stopped_equity)) : 0.05;
                const auto [watchdog_venue_unit, watchdog_ledger_unit] = live_->position_units();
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
            recorder_.flush_orders_for_shutdown(logger_);
        }
        const auto cancel_now = shutdown_.tick(steady_ms(), pipeline_.working_order_ids());
        // The deadline is checked before each write, not only at the top of the tick: a venue slow enough that one
        // cancel takes most of the budget must not be handed the next id, and the write itself is bounded (800 ms,
        // `TcpVenueTransport`) so one call can no longer eat the whole sequence.
        std::size_t cancels = 0;
        for (const uint64_t order_id : cancel_now)
        {
            if (shutdown_.expired(steady_ms())) break;
            if (pipeline_.cancel_order(order_id)) ++cancels;
        }
        if (cancels > 0 && live_ != nullptr && live_->enabled())
        {
            // Only after a round of cancels. `settle_queries()` waits up to `query_timeout_ms` (1.5 s by default)
            // for the venue's `PENDING` answer, and asking on every tick turned the shutdown into a run of 1.5 s
            // blocks -- measured 2026-11-27, twice (13 s, no line). The answers themselves still arrive through
            // `drain()` at the top of this loop, which is what applies them; the query's own write now fails
            // inside the same 800 ms bound when the peer has gone.
            live_->venue()->settle_queries();
        }
        if (shutdown_.finished())
        {
            logger_.log(shutdown_.to_log_string());
            if (live_ != nullptr) live_->stop_session();
            return;
        }
        // Its own clock: 50 ms is a fifth of the cancel retry, so a retry round is not stretched by the tick, and a
        // stop that has nothing to do for a moment wakes again without waiting for a market event.
        std::this_thread::sleep_for(kShutdownTick);
    }
}

void CloseOutController::close_out(bool deliver_at_end)
{
    // The session's end, before the final mark: closing the position is what makes the [PNL] below a realized
    // result rather than a mark, and pricing the exit is the only way to say what the mark was optimistic by.
    // A live venue's fill is a report, not a return value: the close needs the same drain the run uses, for a
    // bounded moment, or a filled exit is reported as `no_liquidity=1` and its position stays on the ledger.
    //
    // The pump it installs is momentary and only when the run has none; the session-wide pump installed for a live run
    // (`Application::run_l2_session_mode`) is kept. Until 2026-12-24 every close cleared it, and `close_out()` runs on
    // the daily STANDBY boundary (00:00-00:01 in both live profiles): after that boundary `send_close_order` saw
    // `venue_pump_ == nullptr`, took the replay branch, the global `--post-only` override marked the kill-switch close
    // a post-only limit order (`ORDER ... PostOnly`, not a reduce-only `CLOSE`), it never filled, the wait was skipped
    // and the tripped seat kept its position on the account for the rest of the session.
    const bool had_pump = pipeline_.has_venue_pump();
    if (live_enabled_ && !had_pump)
        pipeline_.set_venue_pump([this] { if (live_ != nullptr) live_->drain(); });
    const WindDownSummary wind_down = pipeline_.close_out(pipeline_.last_event_ts(), deliver_at_end);
    if (live_enabled_ && !had_pump) pipeline_.set_venue_pump(nullptr);
    if (wind_down.attempted()) logger_.log("[WIND-DOWN] ", wind_down.to_log_string());
}

void CloseOutController::final_mark(double final_mid)
{
    if (final_mid > 0.0)
    {
        portfolio_.mark_to_market({{cfg_.symbol, final_mid}});
    }
    else if (const PortfolioPosition* carried = portfolio_.find_position(cfg_.symbol);
             carried != nullptr && carried->quantity != 0)
    {
        // The feed ended on a book with no bid or offer, so there is no price for the position it left behind. The
        // run finishes and reconciles; what it does not do is print cash as if it were equity -- an unmarked short
        // is a liability, and a reader cannot see one that was valued at zero.
        portfolio_.declare_unmarked();
        logger_.log("[MARK] missing symbol=", cfg_.symbol, " quantity=", carried->quantity,
                    " reason=no_positive_midpoint equity_is_n/a");
    }
}

void CloseOutController::finalize_inventory_cap()
{
    // The reduction slice's last period closes here, after the final mark and before the line it prints on: a position
    // still above the boundary when the feed stopped contributes its time and its PnL rather than vanishing.
    pipeline_.finalize_inventory_cap();
}

void CloseOutController::settle_residual()
{
    if (!cfg_.settle_residual) return;
    // The exit a replay cannot print: `--close-out` above went out against a touch that no print restores, so the
    // position is marked and this line says what handing it over would cost. Its own line, so the [PNL] above
    // keeps the definition every recorded run has.
    const ResidualSettlement settlement =
        pipeline_.settle_residual(cfg_.settle_taker_bps, cfg_.settle_slippage_ticks);
    if (settlement.attempted()) logger_.log("[SETTLE] ", settlement.to_log_string());
}

bool CloseOutController::finished() const
{
    return shutdown_.finished();
}
