#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "lines/reconciliation.h"

struct AppConfig;
struct InstrumentSpec;
class IMarketEventReader;
class LiveVenue;
class Logger;
class Pipeline;
class Portfolio;
class TcpVenueTransport;
class WebSocketFeed;

// The live session's venue leg and its socket. It owns the transport, the adapter, the line queue the
// receive thread fills and the consumer drains, and the websocket feed. The order path above the adapter
// is shared with a replay of a recorded leg, so that chain lives in `L2Session`; this object is the part
// that only a live session has.
class LiveVenueDriver
{
   public:
    LiveVenueDriver(const AppConfig& cfg, const InstrumentSpec& instrument, Logger& logger, bool live);
    ~LiveVenueDriver();

    LiveVenueDriver(const LiveVenueDriver&) = delete;
    LiveVenueDriver& operator=(const LiveVenueDriver&) = delete;

    // The order leg: with `--live-orders` the venue is the relay's order channel instead of the in-process
    // matcher. The adapter is an `IMatchingEngine` like the other two, so the broker, the recorder and the
    // gateway above it are unchanged.
    void start_order_leg();

    void log_mode_line() const;

    [[nodiscard]] bool enabled() const;
    LiveVenue* venue() const;

    // The venue's answers, applied on the consuming thread. Returns how many lines were applied.
    std::size_t drain();
    // The queries' answers share the socket with the reports, and a query can be asked before the pipeline
    // exists or while a caller is inside its own walk, so the pump applies the three query frames and leaves
    // everything else queued, in order, for the drain the pipeline already performs.
    void install_query_pump();

    // `--starting-cash=venue` asks the account instead of the operator. A venue that does not answer is a run
    // that would open on a guess, so it refuses rather than defaulting.
    double starting_cash() const;

    // The venue's account against the ledger's opening balance, before anything is quoted.
    void log_start_recon(Portfolio& portfolio, double starting_cash_usd);

    // A live venue's answers carry no timestamp, and a recorded order leg is released on one: the report
    // clock is the run's own market clock, one microsecond before the event this run is about to apply it at.
    void attach_pipeline(Pipeline& pipeline);

    // The websocket feed, opened beside the file readers it stands in for.
    void start_market_feed();
    std::unique_ptr<IMarketEventReader> take_events();
    // Whether the market feed ended without the session asking it to (see WebSocketFeedSummary::ended_unexpectedly).
    bool feed_ended_unexpectedly() const;
    // Whether the at=start position check failed (a carried position or an unverifiable one); the caller refuses to
    // start quoting on it (owner 2026-12-11).
    bool start_position_break() const { return start_position_break_; }
    // Whether the at=end position check was clean (venue and ledger flat and agreeing): only then may the session
    // remove its dirty lock (owner 2026-12-11 P1).
    bool end_position_clean() const { return end_position_clean_; }
    void stop_session();

    // The venue's fills do not stop when the feed does: drain until the venue is quiet, bounded.
    void drain_until_quiet();

    // The account's own half, asked after the last event and the final mark, then the transport closed.
    void log_end_recon(Portfolio& portfolio, double final_mid);

    // The socket is closed and its receive thread joined before this line is logged.
    void stop_market_feed_and_log();

    // The unit each side counts a quantity in, from the one place that names it.
    std::pair<PositionUnits, PositionUnits> position_units() const;

   private:
    void drain_query_answers();

    const AppConfig& cfg_;
    const InstrumentSpec& instrument_;
    Logger& logger_;
    bool live_;
    bool start_position_break_{false};
    bool end_position_clean_{false};
    std::unique_ptr<TcpVenueTransport> live_transport_;
    std::unique_ptr<LiveVenue> live_venue_;
    std::mutex venue_lines_mutex_;
    std::vector<std::string> venue_lines_;
    std::unique_ptr<WebSocketFeed> live_feed_;
    std::unique_ptr<IMarketEventReader> live_events_;
    std::function<void()> stop_session_;
};
