#include "app/live_venue_driver.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <utility>

#include "accounting/portfolio.h"
#include "app/app_config.h"
#include "app/pipeline.h"
#include "common/instrument_spec.h"
#include "common/types.h"
#include "lines/live_venue.h"
#include "lines/tcp_venue_transport.h"
#include "market/market_data_adapter.h"
#include "market/ws_feed.h"
#include "strategy/decouple/seat_envelope.h"
#include "utils/logger.h"

LiveVenueDriver::LiveVenueDriver(const AppConfig& cfg, const InstrumentSpec& instrument,
                                 Logger& logger, bool live)
    : cfg_(cfg), instrument_(instrument), logger_(logger), live_(live)
{
}

LiveVenueDriver::~LiveVenueDriver() = default;

void LiveVenueDriver::start_order_leg()
{
    if (!cfg_.live_orders) return;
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
    live_transport_ = std::make_unique<TcpVenueTransport>(cfg_.venue_endpoint.substr(0, colon),
                                                          static_cast<uint16_t>(port));
    // A start that never finishes has to name the step it stopped on: measured 2026-11-29, the NES seat's engine
    // printed `[Mode]` and nothing else for a hundred minutes, and the journal could not say whether it was the
    // transport, the equity query or the market feed that held it -- the unit was stopped with SIGKILL and the
    // end-of-run lines went with it. One line per step costs a line and makes the next hang a named step.
    logger_.log("[START] step=venue-transport endpoint=", cfg_.venue_endpoint);
    if (!live_transport_->connect())
        throw std::runtime_error("the venue endpoint " + cfg_.venue_endpoint +
                                 " refused the connection: start the relay's order channel first");
    live_venue_ = std::make_unique<LiveVenue>(
        *live_transport_,
        LiveVenueConfig{.max_orders = cfg_.venue_max_orders,
                        .max_order_notional_usd = cfg_.venue_max_notional_usd,
                        .quantity_scale = instrument_.quantity_scale,
                        .unit_notional_usd = instrument_.unit_notional_usd,
                        .multiplier = instrument_.multiplier,
                        .max_orders_per_second = cfg_.venue_orders_per_second});
    // The transport's receive thread only queues a line; the adapter sees it on the consuming thread, so
    // every accounting mutation happens where the replay already mutates it.
    live_transport_->set_line_handler(
        [this](std::string_view line)
        {
            std::lock_guard<std::mutex> guard(venue_lines_mutex_);
            venue_lines_.emplace_back(line);
        });
}

void LiveVenueDriver::log_mode_line() const
{
    logger_.log("[Mode: WebSocket] endpoint=", cfg_.ws_host, ":", cfg_.ws_port,
                " target=", cfg_.ws_target, " symbol=", cfg_.symbol,
                " strategy=", cfg_.strategy_name,
                " queue_model=", queue_model_name(cfg_.queue_model),
                " maker_fee_rate=", instrument_.maker_fee_rate,
                " min_commission_per_order=", instrument_.min_commission_per_order,
                " regulatory_fee_rate=", instrument_.regulatory_fee_rate,
                " clearing_fee_per_share=", instrument_.clearing_fee_per_share,
                " audit_fee_per_share=", instrument_.audit_fee_per_share,
                " maker_rebate_per_share=", instrument_.maker_rebate_per_share,
                " fee_per_share=", instrument_.fee_per_share);
}

bool LiveVenueDriver::enabled() const
{
    return live_venue_ != nullptr;
}

LiveVenue* LiveVenueDriver::venue() const
{
    return live_venue_.get();
}

std::size_t LiveVenueDriver::drain()
{
    if (!live_venue_) return 0;
    std::vector<std::string> lines;
    {
        std::lock_guard<std::mutex> guard(venue_lines_mutex_);
        lines.swap(venue_lines_);
    }
    for (const std::string& line : lines) live_venue_->on_frame(line);
    return lines.size();
}

void LiveVenueDriver::drain_query_answers()
{
    std::vector<std::string> lines;
    {
        std::lock_guard<std::mutex> guard(venue_lines_mutex_);
        lines.swap(venue_lines_);
    }
    std::vector<std::string> reports;
    for (const std::string& line : lines)
    {
        const bool answer = line.rfind("PENDING", 0) == 0 || line.rfind("EQUITY", 0) == 0 ||
                            line.rfind("POSITION", 0) == 0;
        if (answer) live_venue_->on_frame(line);
        else reports.push_back(line);
    }
    if (!reports.empty())
    {
        // Put them back at the front, because they arrived before whatever the reader queued meanwhile.
        std::lock_guard<std::mutex> guard(venue_lines_mutex_);
        reports.insert(reports.end(), venue_lines_.begin(), venue_lines_.end());
        venue_lines_.swap(reports);
    }
}

void LiveVenueDriver::install_query_pump()
{
    if (live_venue_) live_venue_->set_query_pump([this] { drain_query_answers(); });
}

double LiveVenueDriver::starting_cash() const
{
    // The cash the ledger opens with. `--starting-cash=venue` asks the account instead of the operator: an account its
    // own tests trade has a balance that moves, and this number is the exposure ceiling and the kill switch's baseline,
    // not only the opening balance -- so a figure copied into a live file is a risk limit for an account that no longer
    // exists. A venue that does not answer is a run that would open on a guess, so it refuses rather than defaulting.
    double starting_cash_usd = cfg_.starting_cash_usd;
    if (cfg_.starting_cash_from_venue)
    {
        if (!live_venue_)
            throw std::invalid_argument(
                "--starting-cash=venue needs a live venue: a replay has no account to ask (pass the figure, or run "
                "with --live-orders and the relay's order channel)");
        logger_.log("[START] step=equity-query (the venue's USDT equity, which the ledger opens on)");
        // A transient answer must not lose a whole window. Two failures are measured here: the relay's venue session
        // is still settling when the engine connects (the order channel accepts the engine before the venue login has
        // answered), and the venue's REST can time out. One unanswered query used to end the run: on 2026-12-08 the
        // DNA 06:00 window died on the first answer, and the restart loop then exhausted the unit's start limit
        // against a relay that had already left with the first engine. The bounded retry keeps the "never open on a
        // guess" rule -- it refuses at the end of the clock -- while not reading one second of silence as a verdict.
        constexpr int kEquityAttempts = 10;
        constexpr auto kEquityRetryDelay = std::chrono::milliseconds(1500);
        bool answered = false;
        for (int attempt = 1; attempt <= kEquityAttempts && !answered; ++attempt)
        {
            answered = live_venue_->refresh_equity() && live_venue_->venue_equity_usd().has_value();
            if (!answered && attempt < kEquityAttempts)
                logger_.log("[START] equity-query attempt ", attempt, "/", kEquityAttempts,
                            " did not answer; retrying");
            if (!answered && attempt < kEquityAttempts) std::this_thread::sleep_for(kEquityRetryDelay);
        }
        if (!answered)
            throw std::runtime_error(
                "--starting-cash=venue: the venue did not answer the equity query in " +
                std::to_string(kEquityAttempts) + " attempts; refusing to open the ledger on a guess (the operator's "
                "file is /etc/toyquant/live.env, and `tools/live/okx_probe.py equity` is the same question)");
        starting_cash_usd = *live_venue_->venue_equity_usd();
        if (!(starting_cash_usd > 0.0))
            throw std::runtime_error("--starting-cash=venue: the venue reports an equity of " +
                                     std::to_string(starting_cash_usd) + ", which is not a balance to open on");
        // Said out loud, because the at-start line below is now a comparison of the venue with itself: the accounting
        // check is the at-end line, and a reader who did not know that would read `ok` as a measurement it is not.
        logger_.log("[RECON] baseline starting_cash_usd=", starting_cash_usd,
                    " source=venue-adopted at=start (the at=start comparison below is therefore a tautology; "
                    "at=end is the accounting check)");
    }
    return starting_cash_usd;
}

void LiveVenueDriver::log_start_recon(Portfolio& portfolio, double starting_cash_usd)
{
    if (!live_venue_) return;
    const bool answered = live_venue_->refresh_equity();
    const std::optional<double> venue_equity =
        answered ? live_venue_->venue_equity_usd() : std::nullopt;
    // The quantity half of the same question, at the same moment. A resumed session puts positions back from a
    // file, and the venue is the only one that can say whether those are still the positions it holds.
    const std::optional<std::int64_t> venue_position =
        live_venue_->refresh_position() ? live_venue_->venue_position() : std::nullopt;
    const PortfolioMetrics opening = portfolio.metrics();
    std::optional<double> ledger_equity;
    if (opening.marks_complete) ledger_equity = opening.equity;
    const double reference = ledger_equity.value_or(starting_cash_usd);
    // One basis point of the account with a cent floor: a venue mark and the run's midpoint differ by about a
    // basis point of the position, while a missing fee is around a basis point of a small account -- so this is
    // the width at which a real accounting break is not hidden by the mark. Ten basis points was tried first and
    // a 64 to 76 USD gap on an 80k demo account read `ok`.
    const double tolerance = std::max(0.05, 0.0001 * std::abs(reference));
    logger_.log("[RECON] at=start ",
                reconcile_equity(venue_equity, ledger_equity, tolerance).to_log_string());
    const auto* opening_held = portfolio.find_position(cfg_.symbol);
    const std::optional<std::int64_t> opening_position =
        opening_held != nullptr ? std::optional<std::int64_t>(opening_held->quantity)
                                : std::optional<std::int64_t>(0);
    // What each number is counted in, stated from both sides by the one place that names it.
    const auto [venue_unit, ledger_unit] = position_units();
    const VenuePositionCheck start_position =
        reconcile_position(venue_position, opening_position, 0, venue_unit, ledger_unit);
    logger_.log("[RECON] at=start position ", start_position.to_log_string());
    // The hard gate (owner 2026-12-11): a *measured* break -- the venue carries a position the ledger does not, or the
    // two settlements disagree -- may not start quoting, because the ledger would assume flat and the inventory cap and
    // kill switch would not see the position. An `unknown` reading (the venue did not answer) is the pre-existing
    // warning, not a refusal: the venue can be unreachable for a moment at start, and the [RECON] line already says so.
    start_position_break_ = start_position.venue_known && start_position.ledger_known &&
                            start_position.units_agree() && start_position.broken();
}

void LiveVenueDriver::attach_pipeline(Pipeline& pipeline)
{
    if (!live_venue_) return;
    live_venue_->set_report_clock(
        [&pipeline]
        {
            const uint64_t now = pipeline.last_event_ts();
            return now > 0 ? now - 1 : 0;
        });
}

void LiveVenueDriver::start_market_feed()
{
    if (!live_) return;
    live_feed_ = std::make_unique<WebSocketFeed>(
        WebSocketFeed::Endpoint{cfg_.ws_host, cfg_.ws_port, cfg_.ws_target},
        WebSocketFeed::Options{
            .ring_capacity = cfg_.ws_ring_capacity == 0 ? WebSocketFeed::kLiveRingCapacity
                                                       : cfg_.ws_ring_capacity,
            .live_seconds = cfg_.ws_seconds,
            .idle_wait_us = cfg_.idle_wait_us});
    logger_.log("[START] step=market-feed endpoint=", cfg_.ws_host, ":", cfg_.ws_port, " target=", cfg_.ws_target);
    live_feed_->start();
    live_events_ = live_feed_->event_reader();
    logger_.log("[START] step=session (the first event is the next line that matters)");
    // A signalled session ends by stopping the feed it is reading: the consumer's `done` has already cancelled and
    // confirmed, so the only thing left is to let `feed->run()` return.
    stop_session_ = [this]
    {
        if (live_feed_) live_feed_->stop();
    };
}

std::unique_ptr<IMarketEventReader> LiveVenueDriver::take_events()
{
    return std::move(live_events_);
}

bool LiveVenueDriver::feed_ended_unexpectedly() const
{
    return live_feed_ != nullptr && live_feed_->summary().ended_unexpectedly;
}

void LiveVenueDriver::stop_session()
{
    if (stop_session_) stop_session_();
}

void LiveVenueDriver::drain_until_quiet()
{
    if (!live_venue_) return;
    const auto quiet_deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
    int quiet_polls = 0;
    while (std::chrono::steady_clock::now() < quiet_deadline && quiet_polls < 10)
    {
        if (drain() == 0) ++quiet_polls;
        else quiet_polls = 0;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

void LiveVenueDriver::log_end_recon(Portfolio& portfolio, double final_mid)
{
    if (!live_venue_) return;
    // Whatever arrived after the last event is applied before the summary is written, so [VENUE] and [RECON]
    // describe the same moment. Its own label, because ADR 0005 decision 6 keeps a venue round trip out of
    // [LATENCY]: the fields here count frames and refusals, and this run measures no latency at all.
    drain();
    // The account's own half, asked after the last event and the final mark so both sides describe the same
    // moment. A venue that cannot answer prints `n/a` and `status=unknown` rather than a zero that reads like
    // agreement; a position the ledger could not mark makes the ledger side `n/a` for the same reason.
    const std::optional<double> venue_equity =
        live_venue_->refresh_equity() ? live_venue_->venue_equity_usd() : std::nullopt;
    // The quantity half of the same question, asked at the same moment: equity cannot see a position the venue
    // closed while the run's report of it was still in flight, and a run that ends like that is not reconciled.
    const std::optional<std::int64_t> venue_position =
        live_venue_->refresh_position() ? live_venue_->venue_position() : std::nullopt;
    // A report that arrived while the balance was asked for is still the account's, and the comparison below
    // has to be made after it. The query pump leaves reports queued for exactly this drain, and the mark is
    // refreshed because a fill moves cash and a position and `metrics()` reads the mark it was last given.
    drain();
    if (final_mid > 0.0) portfolio.mark_to_market({{cfg_.symbol, final_mid}});
    const auto& counters = live_venue_->counters();
    logger_.log("[VENUE] endpoint=", cfg_.venue_endpoint, " connected=",
                live_transport_->connected() ? "yes" : "no", " frames_sent=",
                live_transport_->frames_sent(), " frames_received=",
                live_transport_->frames_received(), " orders=", counters.orders_sent,
                " cancels=", counters.cancels_sent, " refused_by_adapter=",
                counters.refused_by_adapter, " write_failures=", counters.transport_failures,
                " reports=", counters.reports_decoded, " dropped=", counters.frames_dropped,
                " duplicates=", counters.duplicate_reports,
                // The daily report's split (owner 2026-12-10): the venue's own order rejections, and the
                // restart-collision class it excludes from the red line.
                " venue_rejected=", counters.venue_rejections,
                " client_id_collisions=", counters.client_id_collisions,
                " max_orders=", cfg_.venue_max_orders,
                " max_notional_usd=", cfg_.venue_max_notional_usd,
                " orders_per_second=", cfg_.venue_orders_per_second,
                " rate_limited=", counters.rate_limited,
                // The session cap's own count and whether the latch fired: the daily report reads these, and
                // `session_cap_reached=1` explains a session that hit its budget at zero refusals.
                " cap_refused=", counters.cap_refused,
                " session_cap_reached=", live_venue_->session_cap_reached() ? 1 : 0);
    const PortfolioMetrics account = portfolio.metrics();
    std::optional<double> ledger_equity;
    if (account.marks_complete) ledger_equity = account.equity;
    // The venue marks the position at its own price and the ledger at the last midpoint, so a mark differs by
    // about a basis point of the position, not of the account; one basis point of the account with a cent floor
    // is the width a real accounting break has to exceed, and it is what caught the demo's stale base.
    const double tolerance = ledger_equity ? std::max(0.05, 0.0001 * std::abs(*ledger_equity)) : 0.05;
    logger_.log("[RECON] at=end ", reconcile_equity(venue_equity, ledger_equity, tolerance).to_log_string());
    // The venue's quantity against the ledger's, because the equity line above cannot see a position the venue
    // closed while the run's report of it was still in flight. A symbol the ledger never traded is flat.
    const auto* held = portfolio.find_position(cfg_.symbol);
    const std::optional<std::int64_t> ledger_position =
        held != nullptr ? std::optional<std::int64_t>(held->quantity) : std::optional<std::int64_t>(0);
    // The same two unit statements as the start line, from the same one place.
    const auto [venue_unit, ledger_unit] = position_units();
    const VenuePositionCheck end_position =
        reconcile_position(venue_position, ledger_position, 0, venue_unit, ledger_unit);
    logger_.log("[RECON] at=end position ", end_position.to_log_string());
    // "Clean" means flat **and** agreeing (owner 2026-12-11 P1; the dirty lock's reason says "removed only by a clean
    // end recon with a flat position"). Since 2026-12-30 a clean stop is cancel-only by default, so a matching carrying
    // recon is the normal carried-stop shape: it is NOT a clean end, and the lock stays for the operator to unlock
    // after verifying the venue position (a flat start still refuses at the at-start position break; an adopted start
    // is the intended carried-start route). A matched carry is logged as `position_break=0 status=ok`; the lock's
    // kept line names the carried position.
    const bool flat_end = venue_position.has_value() && *venue_position == 0 &&
                          ledger_position.has_value() && *ledger_position == 0;
    end_position_clean_ = end_position.venue_known && end_position.ledger_known &&
                          end_position.units_agree() && !end_position.broken() && flat_end;
    live_transport_->disconnect();
}

void LiveVenueDriver::stop_market_feed_and_log()
{
    if (!live_feed_) return;
    // The socket is closed and its receive thread joined before this line is logged, so the
    // counters are the session's final ones rather than a race with a reader still draining.
    live_feed_->stop();
    logger_.log("[WS] ", live_feed_->summary().to_log_string());
}

std::pair<PositionUnits, PositionUnits> LiveVenueDriver::position_units() const
{
    return std::pair<PositionUnits, PositionUnits>(
        PositionUnits{live_venue_->venue_units_per_coin(), live_venue_->venue_coin()},
        PositionUnits{static_cast<std::int64_t>(instrument_.quantity_scale), base_coin_of(instrument_.symbol)});
}

namespace
{
// The contract cap the adopted bound reads for a seat without the USD-cap rule: the schedule row in force at the
// current UTC minute when it sets a cap, else an explicit --inventory-limit override, else 0 (no contract cap -- the
// USD-cap and max-exposure rules still bound, and a seat with neither is refused as unbounded). The row comes first
// because `set_regime` overwrites the strategy's inventory limit with the row's cap (and `hot_config_l_max_ct` uses the
// same rule): adopting above a row cap that the strategy will then enforce would be an over-bound start the bound check
// called clean. A USD-cap seat (K>0, N0>0) does not use this: its cap is L0_ct(P) at the adoption mark.
int64_t effective_inventory_limit_units(const AppConfig& cfg)
{
    if (!cfg.schedule.empty())
    {
        std::vector<ScheduleRow> rows;
        std::string schedule_error;
        if (parse_schedule(cfg.schedule, rows, schedule_error))
        {
            const auto epoch_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::system_clock::now().time_since_epoch())
                                      .count();
            const int minute = static_cast<int>((epoch_ms / 60'000) % 1'440);
            for (const ScheduleRow& row : rows)
            {
                if (row.start_minute <= minute && minute < row.stop_minute)
                {
                    if (row.inventory_limit > 0) return static_cast<int64_t>(row.inventory_limit);
                    break;
                }
            }
        }
    }
    if (cfg.inventory_limit_override > 0) return cfg.inventory_limit_override;
    return 0;
}

std::string number_text(double value)
{
    std::ostringstream stream;
    stream << value;
    return stream.str();
}

std::string ids_text(const std::vector<uint64_t>& ids)
{
    std::ostringstream stream;
    for (std::size_t index = 0; index < ids.size(); ++index)
    {
        if (index != 0) stream << ',';
        stream << ids[index];
    }
    return stream.str();
}
}  // namespace

AdoptBoundResult evaluate_adopt_bound(int64_t q_units, int64_t venue_units_per_coin, const std::string& venue_coin,
                                      double mark_px, const AdoptBoundInputs& inputs)
{
    AdoptBoundResult out;
    out.q_units = q_units;
    // One contract in engine units: contract_size (coin per contract) x quantity_scale (units per coin), the same
    // conversion the instrument spec and the strategy's L0 arithmetic use.
    out.units_per_contract = static_cast<int64_t>(
        std::llround((inputs.contract_size > 0.0 ? inputs.contract_size : 1.0) *
                     static_cast<double>(inputs.quantity_scale == 0 ? 1 : inputs.quantity_scale)));
    if (inputs.quantity_scale == 0 || out.units_per_contract <= 0)
    {
        out.refused = true;
        out.reason = "units-per-contract-invalid";
        return out;
    }
    // The venue's convention has to be this engine's: a quantity counted differently is not a quantity to adopt (the
    // `reconcile_position` rule). A missing convention, a different units-per-coin or another coin is refused.
    const std::string expected_coin = inputs.coin.empty() ? base_coin_of(inputs.symbol) : inputs.coin;
    if (venue_units_per_coin != static_cast<int64_t>(inputs.quantity_scale) || venue_coin.empty() ||
        venue_coin != expected_coin)
    {
        out.refused = true;
        out.reason = "position-units-mismatch";
        return out;
    }
    if (!(mark_px > 0.0) || !std::isfinite(mark_px))
    {
        out.refused = true;
        out.reason = "position-mark-unknown";
        return out;
    }
    // The venue's net position is whole contracts; a fraction of one is not a position this engine can book or cap.
    if (q_units % out.units_per_contract != 0)
    {
        out.refused = true;
        out.reason = "position-off-grid";
        return out;
    }
    out.q_contracts = q_units / out.units_per_contract;
    out.cap_usd = inputs.max_exposure_usd > 0.0 ? inputs.max_exposure_usd : 0.0;
    const double ct_val = (inputs.contract_size > 0.0 ? inputs.contract_size : 1.0) *
                          (inputs.multiplier > 0.0 ? inputs.multiplier : 1.0);
    // Exposure = |q_ct| * P * ctVal, with P the venue's own mark (not the book's last mid: there is no book yet).
    out.exposure_usd = static_cast<double>(std::llabs(out.q_contracts)) * mark_px * ct_val;
    // L_max_ct: the same effective-cap rule the strategy quotes under -- L0_ct(P) = max(1, floor(K*N0/(P*ctVal))) for
    // a USD-cap seat, else the schedule-row/--inventory-limit contract cap. A non-integral inventory cap is refused
    // rather than silently floored: a cap is a bound, and a bound nobody can restate is not one.
    if (inputs.usd_cap_k > 0.0 && inputs.target_notional_usd > 0.0)
    {
        out.l_max_ct = decouple::seat::contracts(inputs.usd_cap_k, inputs.target_notional_usd, mark_px, ct_val);
    }
    else if (inputs.inventory_limit_units > 0)
    {
        if (inputs.inventory_limit_units % out.units_per_contract != 0)
        {
            out.refused = true;
            out.reason = "inventory-cap-off-grid";
            return out;
        }
        out.l_max_ct = inputs.inventory_limit_units / out.units_per_contract;
    }
    // Fail closed on a position with no configured bound at all: an adopted position that no cap can see is the
    // hazard the whole gate exists for. A zero max_exposure_usd is "off" and leaves only L_max; a 0 L_max is only
    // allowed when the USD cap bounds the seat.
    if (out.l_max_ct <= 0 && out.cap_usd <= 0.0)
    {
        out.refused = true;
        out.reason = "position-unbounded";
        return out;
    }
    const int64_t abs_contracts = std::llabs(out.q_contracts);
    out.over_cap = out.l_max_ct > 0 && abs_contracts > out.l_max_ct;
    out.over_exposure = out.cap_usd > 0.0 && out.exposure_usd > out.cap_usd + 1e-9;
    out.over_bound = out.over_cap || out.over_exposure;
    out.drain = out.over_bound && inputs.adopt_over_cap == "drain";
    out.evaluated = true;
    return out;
}

AdoptStartResult run_adopt_start(LiveVenue& venue, const AdoptBoundInputs& bound, const AdoptTiming& timing,
                                 const std::function<void(const std::string&)>& log)
{
    AdoptStartResult result;
    auto refuse = [&result](const std::string& reason, std::vector<uint64_t> remaining = {})
    {
        result.refused = true;
        result.reason = reason;
        result.remaining_ids = std::move(remaining);
        return result;
    };
    auto settle = [](int milliseconds)
    {
        if (milliseconds > 0) std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
    };
    const int cancel_rounds = std::max(1, timing.cancel_rounds);
    const int no_progress_limit = std::max(1, timing.no_progress_limit);
    const int sequence_attempts = std::max(1, timing.sequence_attempts);
    const int equity_attempts = std::max(1, timing.equity_attempts);

    // 1. Capability probe: a read-only instrument-scoped pending query, before any cancel is issued. An old relay
    // that does not know `PENDING_INST` answers nothing (or a REJECT for an order id it does not hold), so the wait
    // ends without a list and the start refuses -- no cancel leaves this process on a relay it cannot trust.
    if (!venue.refresh_pending_inst() || !venue.pending_inst_ids().has_value())
        return refuse("relay-lacks-pending-inst");

    // 2. Cancel-to-zero and stable-q, bounded. A late fill, a pending reappearance or an unstable q repeats the whole
    // sequence (the next pass cancels whatever reappeared and re-reads q); after the last pass it refuses.
    for (int attempt = 1; attempt <= sequence_attempts; ++attempt)
    {
        // 2a. Instrument-scoped cancel loop: only ids this instrument's `PENDING_INST` listed, one CANCEL each, and
        // every round must make progress (a shrinking or emptying pending set) or the loop refuses. Never the old
        // account-wide `PENDING`, never a cancel-all, never another seat's ids.
        int no_progress = 0;
        std::size_t previous = std::numeric_limits<std::size_t>::max();
        bool drained = false;
        for (int round = 1; round <= cancel_rounds; ++round)
        {
            if (!venue.refresh_pending_inst() || !venue.pending_inst_ids().has_value())
                return refuse("pending-inst-unavailable");
            const std::vector<uint64_t> ids = *venue.pending_inst_ids();
            if (ids.empty())
            {
                drained = true;
                break;
            }
            if (previous != std::numeric_limits<std::size_t>::max() && ids.size() >= previous)
                ++no_progress;
            else
                no_progress = 0;
            if (no_progress >= no_progress_limit) return refuse("pending-not-draining", ids);
            previous = ids.size();
            if (log)
                log("[START] step=position-adopt cancel_round=" + std::to_string(round) + " pending=" +
                    std::to_string(ids.size()) + " cancels_sent=" + std::to_string(result.cancels_sent));
            for (const uint64_t id : ids)
            {
                venue.cancel_order(id);
                ++result.cancels_sent;
            }
            settle(timing.cancel_settle_ms);
        }
        if (!drained)
        {
            // One last read names what is still working; an empty list here is a drained set, not a failure.
            if (!venue.refresh_pending_inst() || !venue.pending_inst_ids().has_value())
                return refuse("pending-inst-unavailable");
            const std::vector<uint64_t> ids = *venue.pending_inst_ids();
            if (!ids.empty()) return refuse("pending-not-draining", ids);
        }
        result.pending_at_start = 0;

        // 2b. Position settle: two equal `POSITION_FULL` reads with a pending re-check after each. A pending order
        // reappearing after a q read, or a q that moved between the two reads, is a late fill / new order racing the
        // start: the sequence retries from the cancel loop rather than adopting a number that was already stale.
        bool stable = false;
        LiveVenue::VenuePositionFull first;
        LiveVenue::VenuePositionFull second;
        for (int read = 0; read < 2 && !stable; ++read)
        {
            if (!venue.refresh_position_full() || !venue.venue_position_full().has_value())
                return refuse("position-unknown");
            const LiveVenue::VenuePositionFull answer = *venue.venue_position_full();
            if (!venue.refresh_pending_inst() || !venue.pending_inst_ids().has_value())
                return refuse("pending-inst-unavailable");
            if (!venue.pending_inst_ids()->empty()) break;  // pending reappeared: retry the cancel loop
            if (read == 0)
            {
                first = answer;
                settle(timing.q_settle_ms);
                continue;
            }
            second = answer;
            stable = first.units == answer.units && first.units_per_coin == answer.units_per_coin &&
                     first.coin == answer.coin;
        }
        if (!stable) continue;

        // 2c. Shape checks before the equity read: convention, mark, contract grid. Any unknown is a refusal (never a
        // zero); any invalid shape refuses before a quote and before any adoption.
        if (!(second.mark_px > 0.0) || !std::isfinite(second.mark_px)) return refuse("position-mark-unknown");
        if (second.units_per_coin <= 0) return refuse("position-units-mismatch");
        const int64_t units_per_contract = static_cast<int64_t>(
            std::llround((bound.contract_size > 0.0 ? bound.contract_size : 1.0) *
                         static_cast<double>(bound.quantity_scale == 0 ? 1 : bound.quantity_scale)));
        if (units_per_contract <= 0) return refuse("units-per-contract-invalid");
        if (second.units % units_per_contract != 0) return refuse("position-off-grid");
        const std::string expected_coin = bound.coin.empty() ? base_coin_of(bound.symbol) : bound.coin;
        if (second.units_per_coin != static_cast<int64_t>(bound.quantity_scale) || second.coin != expected_coin)
            return refuse("position-units-mismatch");

        // 2d. Opening equity read after the settle, at the same moment as adoption: the basis for both the bound and
        // the ledger's opening cash. Bounded retries; a positive finite answer is required, and pending is re-checked
        // once more after the equity read (a quoting order arriving during it is a race, not an adoption).
        bool equity_answered = false;
        for (int retry = 0; retry < equity_attempts && !equity_answered; ++retry)
        {
            equity_answered = venue.refresh_equity() && venue.venue_equity_usd().has_value();
            if (!equity_answered && retry + 1 < equity_attempts) settle(timing.equity_retry_ms);
        }
        if (!equity_answered || !venue.venue_equity_usd().has_value()) return refuse("equity-unknown");
        const double opening_equity = *venue.venue_equity_usd();
        if (!(opening_equity > 0.0) || !std::isfinite(opening_equity)) return refuse("equity-unknown");
        if (!venue.refresh_pending_inst() || !venue.pending_inst_ids().has_value())
            return refuse("pending-inst-unavailable");
        if (!venue.pending_inst_ids()->empty()) continue;

        // 2e. The safety bound. Over-bound refuses by default; `drain` (explicit owner key) adopts it to be worked
        // down closing-side-only through the per-view clamp -- no flatten, no flip, never automatic.
        const AdoptBoundResult bounded =
            evaluate_adopt_bound(second.units, second.units_per_coin, second.coin, second.mark_px, bound);
        if (bounded.refused) return refuse(bounded.reason);
        if (bounded.over_bound && bound.adopt_over_cap != "drain")
        {
            std::ostringstream reason;
            reason << "position-over-bound q=" << second.units << " q_ct=" << bounded.q_contracts
                   << " l_max_ct=" << bounded.l_max_ct << " exposure_usd=" << bounded.exposure_usd
                   << " cap_usd=" << bounded.cap_usd;
            return refuse(reason.str());
        }
        const bool drain = bounded.over_bound;
        const std::string mode = drain ? "adopt-drain" : "adopt";
        if (log)
            log("[START] step=position-adopt q_units=" + std::to_string(second.units) + " q_contracts=" +
                std::to_string(bounded.q_contracts) + " mark=" + number_text(second.mark_px) + " avg_px=" +
                number_text(second.avg_px) + " equity=" + number_text(opening_equity) + " l_max_ct=" +
                std::to_string(bounded.l_max_ct) + " exposure_usd=" + number_text(bounded.exposure_usd) +
                " cap_usd=" + number_text(bounded.cap_usd) + " pending=0 mode=" + mode + " cancels=" +
                std::to_string(result.cancels_sent));

        result.q_units = second.units;
        result.q_contracts = bounded.q_contracts;
        result.mark_px = second.mark_px;
        result.avg_px = second.avg_px;
        result.opening_equity_usd = opening_equity;
        result.l_max_ct = bounded.l_max_ct;
        result.exposure_usd = bounded.exposure_usd;
        result.cap_usd = bounded.cap_usd;
        result.drain = drain;
        result.pending_at_start = 0;
        return result;
    }
    return refuse("position-unstable");
}

AdoptStartResult LiveVenueDriver::adopt_start()
{
    if (!live_venue_)
        throw std::invalid_argument("adopt_start needs a live venue: --starting-position=venue-adopted is a live order "
                                    "leg's key");
    AdoptBoundInputs bound;
    bound.usd_cap_k = cfg_.usd_cap_k;
    bound.target_notional_usd = cfg_.target_notional_usd;
    bound.inventory_limit_units = effective_inventory_limit_units(cfg_);
    bound.max_exposure_usd = cfg_.max_exposure_usd;
    bound.quantity_scale = instrument_.quantity_scale;
    bound.contract_size = instrument_.contract_size;
    bound.multiplier = instrument_.multiplier;
    bound.symbol = cfg_.symbol;
    bound.coin = base_coin_of(cfg_.symbol);
    bound.adopt_over_cap = cfg_.adopt_over_cap;
    // Named before the first query: a start that hangs here must say which step held it (the unit has its own start
    // budget, and a journal reading `[START] step=position-adopt` is the difference between "the relay never answered
    // PENDING_INST" and "the market feed never opened").
    logger_.log("[START] step=position-adopt (probe -> instrument-scoped cancel -> pending 0 -> two stable q reads -> "
                "opening equity -> bound -> adopt) symbol=", cfg_.symbol, " adopt_over_cap=", cfg_.adopt_over_cap);
    const AdoptStartResult result = run_adopt_start(
        *live_venue_, bound, AdoptTiming{},
        [this](const std::string& line) { logger_.log(line); });
    if (result.refused)
    {
        std::string detail = result.reason;
        if (!result.remaining_ids.empty()) detail += " remaining=" + ids_text(result.remaining_ids);
        logger_.log("[START] step=position-adopt status=refused reason=", detail);
        logger_.log("[GATE] refusing to quote: adopted start refused (", detail,
                    "); no position was adopted, nothing was flattened");
        throw std::runtime_error("at=start position-adopt refused: " + detail);
    }
    return result;
}
