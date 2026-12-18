#include "app/live_venue_driver.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <optional>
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
    end_position_clean_ = end_position.venue_known && end_position.ledger_known &&
                          end_position.units_agree() && !end_position.broken();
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
