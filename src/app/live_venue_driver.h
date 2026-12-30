#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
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

// Phase 3 (stateless Exchange-SSOT start): the inputs and the arithmetic of the adopted position's safety bound. Plain
// values rather than an AppConfig so a unit test can pin every boundary (USD-cap seat, row/inventory cap, exact
// equality, off-grid, units mismatch, unbounded) without building a process.
struct AdoptBoundInputs
{
    double usd_cap_k{0.0};
    double target_notional_usd{0.0};
    // The effective contract cap in engine units (override, else the schedule row in force, else --inventory-limit).
    int64_t inventory_limit_units{0};
    double max_exposure_usd{0.0};
    uint64_t quantity_scale{1};
    double contract_size{1.0};
    double multiplier{1.0};
    std::string symbol;
    std::string coin;
    // `refuse` (default) or `drain` (owner-only, explicit): what an over-bound adopted position does.
    std::string adopt_over_cap{"refuse"};
};

struct AdoptBoundResult
{
    bool evaluated{false};
    bool refused{false};
    std::string reason;
    int64_t q_units{0};
    int64_t q_contracts{0};
    int64_t units_per_contract{0};
    // L_max_ct = L0_ct(P) for a USD-cap seat (K>0, N0>0), else the row/inventory cap in contracts; 0 = no contract cap.
    int64_t l_max_ct{0};
    double exposure_usd{0.0};
    double cap_usd{0.0};
    bool over_cap{false};
    bool over_exposure{false};
    bool over_bound{false};
    bool drain{false};
};

// The bound arithmetic, pure: `|q|` on the contract grid, units agree, `|q_ct| <= L_max_ct` and
// `|q_ct| * P * ctVal <= max_exposure_usd` (when configured). At least one bound must be configured (a position with no
// bound at all is refused as unbounded); exact equality passes. Over-bound is reported, not decided here.
AdoptBoundResult evaluate_adopt_bound(int64_t q_units, int64_t venue_units_per_coin, const std::string& venue_coin,
                                      double mark_px, const AdoptBoundInputs& inputs);

// The adopted-start timings. Defaults bound a start at roughly ten seconds on a healthy relay (the unit's own start
// budget is far larger); a unit test drives the same sequence with zeros so no test waits on a clock.
struct AdoptTiming
{
    int cancel_rounds{5};
    int cancel_settle_ms{400};
    int no_progress_limit{2};
    int sequence_attempts{3};
    int q_settle_ms{400};
    int equity_attempts{5};
    int equity_retry_ms{500};
};

struct AdoptStartResult
{
    bool refused{false};
    std::string reason;
    int64_t q_units{0};
    int64_t q_contracts{0};
    double mark_px{0.0};
    double avg_px{0.0};
    double opening_equity_usd{0.0};
    int64_t l_max_ct{0};
    double exposure_usd{0.0};
    double cap_usd{0.0};
    bool drain{false};
    int pending_at_start{0};
    int cancels_sent{0};
    std::vector<uint64_t> remaining_ids;
};

// The adopted-start sequence, on a connected `LiveVenue` whose query pump is installed (the application's pump):
//   capability probe (read-only PENDING_INST, before any cancel) -> instrument-scoped cancel loop with required
//   progress -> pending 0 -> two stable POSITION_FULL q reads, each followed by a pending re-check -> opening EQUITY
//   -> bound -> adoption values.
// It never sends account-wide `PENDING` or `/cancel-all-orders`, never flattens, and refuses on any unknown answer.
// `run_adopt_start` is the sequence proper (unit-testable); `LiveVenueDriver::adopt_start` wraps it with the run's
// config, logs and the refusal throw.
AdoptStartResult run_adopt_start(LiveVenue& venue, const AdoptBoundInputs& bound, const AdoptTiming& timing = {},
                                 const std::function<void(const std::string&)>& log = {});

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

    // Phase 3: the adopted exchange-SSOT start (`--starting-position=venue-adopted`). Runs `run_adopt_start` with this
    // run's bound inputs and timings, logs `[START] step=position-adopt`, and throws on any refusal -- before a quote
    // and without flattening. The caller seeds the ledger and strategy from the returned values and writes the dirty
    // lock. Not called at all on the flat path (which stays bit-identical).
    AdoptStartResult adopt_start();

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
