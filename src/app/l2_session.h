#pragma once

#include <cstdint>
#include "app/hot_config.h"
#include "app/regime_schedule.h"
#include "app/stale_data_guard.h"
#include "orderbook/l2_market_view.h"
#include "app/runtime_state.h"
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "app/session_state.h"
#include "common/funding.h"
#include "market/l2_replay_feed.h"
#include "market/market_data_validator.h"
#include "utils/stage_profiler.h"

struct AppConfig;
struct InstrumentSpec;
class BookQueueState;
class CloseOutController;
class ShadowState;
class Heartbeat;
class IMatchingEngine;
class L2OrderBook;
class L2ReplayFeed;
class LiveVenueDriver;
class Logger;
class OrderGateway;
class PaperBroker;
class Pipeline;
class Portfolio;
class ReplayDriver;
class RecordedVenue;
class Strategy;
class ThreadedReplayFeed;
class TickRecorder;

// The shared core of one L2 session: the portfolio, the pipeline, the event consumer, the feed and the
// heartbeat. A file replay and a live session differ only in where the readers come from, so this object is
// what the two paths have in common; `ReplayDriver` and `LiveVenueDriver` supply the source, and
// `CloseOutController` and `TickRecorder` are the two parts that run at the session's edges.
class L2Session
{
   public:
    L2Session(const AppConfig& cfg, const InstrumentSpec& instrument, Logger& logger,
              L2OrderBook& book, std::ofstream& orders_out, std::ofstream& trades_out,
              Strategy& strategy, IMatchingEngine& engine, LiveVenueDriver& live,
              TickRecorder& recorder);
    ~L2Session();

    L2Session(const L2Session&) = delete;
    L2Session& operator=(const L2Session&) = delete;

    // The order leg above the raw engine, with the recorded venue and the broker, the order recorder and the
    // gateway in the order they are documented to nest. Shared with a replay of a recorded leg, which is why
    // it lives here rather than in `LiveVenueDriver`.
    void build_order_path();

    void open_portfolio(double starting_cash_usd);
    Portfolio& portfolio();
    const Portfolio& portfolio() const;

    // Phase 3 (stateless Exchange-SSOT start): after `open_portfolio(opening_equity)` and the driver's adopted start,
    // seed the ledger (position q at the adoption mark, entry_fees = 0, opening cash = the venue equity) and the
    // strategy (average entry, open moment and episode mid at adoption), log the `[RECON] baseline` tautology, and
    // hold the adopted-drain latch when the adopted position was over-bound under `adopt_over_cap: drain`. The
    // at-start comparison is a tautology by construction; the at-end recon is the accounting check.
    void adopt_start_position(int64_t q_units, double mark_px, double avg_px, uint64_t entry_ts, bool drain);

    // A resumed session puts the account back where the previous process left it and resolves every order that
    // snapshot listed against the venue, before this process quotes anything.
    void resume_from_snapshot();

    void build_pipeline();
    Pipeline& pipeline();
    const Pipeline& pipeline() const;

    // Every setting the run gives its pipeline, in the order the flags are listed, plus the funding series the
    // pipeline only borrows. `apply_limits` is the application's own risk-control mapping, called between the
    // venue's settings and the accounting's.
    void configure(const std::function<void(Pipeline&)>& apply_limits);

    void start_heartbeat();
    void set_close_out(CloseOutController& close_out);

    // The delivery path: the consumer, the direct or threaded feed, the quiet drain, the summaries and the two
    // recordings' own lines. The source is either the file readers or the live feed's reader.
    void run(ReplayDriver& replay, ReplayPacing pacing);

    // The last feed's validation counts, kept by value because the [L2 DATA] line is printed after the feed is
    // gone: the close-out and the final mark happen first.
    const MarketDataValidationSummary& validation_summary() const;

    double final_mid() const;

    // The run's own report lines, after the close-out has made the account final.
    void log_summary();
    void log_exposure();
    void write_session_snapshot();
    void log_gateway_broker();
    void log_profiler_report();

   private:
    // Phase 5a: the seat's regime table applied at every view the session processes -- the transition line and the
    // strategy's regime move together, so the replay and the live session share one application point.
    void apply_regime(int64_t ts_ms, double mid, bool from_reload = false);
    // The replay has no idle timer: a minute boundary must flush the transition and its cancels before the next event,
    // or the active window's resting orders are exposed to the gap's first trade (2026-11-02: 39 s, two fills).
    void flush_regime_boundary(uint64_t event_ts_ms);
    void refresh_runtime_state();
    // Phase 5a S3: the HALTED lock. A live session reads the day's lock at construction and gates the strategy to
    // Standby while it stands; the kill-switch trip writes it, and the day's first STANDBY clears it.
    void check_halted_lock();
    void trip_halted();
    void clear_halted_state();
    // The adapter's local session order cap latch: checked every tick (like the kill latch), it silences opening
    // orders while the schedule's own STANDBY close-out stays unchanged, holds the position, and never exits.
    void check_adapter_cap();
    void trip_adapter_cap();
    // Phase 5a S6 + Phase 2 (lane B): the SIGHUP hot reload -- the reader's sidecar, validated whole-file and applied
    // at this safe point. A v1 file keeps the legacy schedule-only path; a v2 file is the complete hot snapshot
    // (N0/K/stop/exposure, refresh, skew, mode/drain), armed before the swap and mirrored into the runtime JSON in
    // the same transaction.
    void maybe_reload_config();
    // The invariant's drain state: explicit `mode=drain` or the derived over-cap/over-exposure condition. `update`
    // re-evaluates from the strategy's per-view state; both arm and release log once.
    void update_drain_state();
    void apply_drain_state(bool armed, const std::string& reason);
    void log_drain_armed(const std::string& reason);
    // The instrument constants both the cap arithmetic and the hot validation read.
    [[nodiscard]] double instrument_ct_val() const;
    [[nodiscard]] double instrument_units_per_contract() const;

    void heartbeat_tick(bool market_event);

    RegimeSchedule schedule_;
    double last_view_mid_{0.0};
    L2MarketView last_view_{};
    int64_t last_transition_ts_{0};
    std::string seat_;
    std::string state_dir_;
    bool halted_{false};
    bool kill_latch_seen_{false};
    // Terminal for this process: the adapter's session order budget is spent, so opening orders are silent until a
    // restart re-arms the budget. It does not write the HALTED lock and does not stop the schedule's close-out.
    bool adapter_cap_latched_{false};
    // The refusal count between the last two beats, written into the runtime state as the storm signal.
    std::uint64_t last_refused_delta_{0};
    // Phase 3 adoption markers, copied into the runtime state at every beat: `flat` on every run that did not adopt,
    // else the adopted position, its accounting basis and the start facts. `adopted_drain_` holds an over-bound adopted
    // position closing-side-only across every schedule row until flat (cleared only by a restart).
    std::string starting_position_mode_{"flat"};
    std::int64_t adopted_position_units_{0};
    double adoption_mark_{0.0};
    double opening_equity_usd_{0.0};
    std::string adopted_at_utc_;
    std::uint64_t pending_at_start_{0};
    bool adopted_drain_{false};
    std::string schedule_text_;
    std::string schedule_hash_;
    // Phase 2 (lane B): the effective hot config, its reload audit and the drain state. `hot_config_` is the single
    // copy the strategy/pipeline setters are applied from, the runtime JSON mirrors, and a v2 sidecar's hash is
    // compared against; `config_version_` is the last applied sidecar's version (1 = the startup flags).
    EffectiveHotConfig hot_config_;
    int config_version_{1};
    bool explicit_drain_{false};
    bool drain_armed_{false};
    std::string drain_reason_{"none"};
    // A reload that lowered a cap armed drain at the safe point; the strategy's per-view state is still the old
    // config's until the next view, so the arm is held until a view has been processed under the new config.
    bool drain_reload_pending_{false};
    uint64_t drain_reload_view_seq_{0};
    uint64_t view_seq_{0};
    int64_t last_reload_at_ms_{0};
    uint64_t reload_refusals_{0};
    int last_utc_day_{-1};
    int halted_day_{-1};
    // The adapter refusal count at the previous heartbeat, for the storm test.
    std::uint64_t last_refused_by_adapter_{0};
    // The adapter rate-bound refusal count at the previous heartbeat and the delta since it: the daily report's
    // standby-close stamp needs a window count, which is the sum of these deltas, and the counter itself is monotonic
    // per process (`LiveVenue::counters_.rate_limited`).
    std::uint64_t last_venue_rate_limited_{0};
    std::uint64_t last_venue_rate_limited_delta_{0};
    // The lock file this session read or wrote: the clear must remove *that* file, not the current day's path, or a
    // clear that crosses UTC midnight leaves the trip's lock on disk (2026-12-11 audit).
    std::string halted_lock_path_;
    bool last_view_valid_{false};
    // Phase 5b: the last event's timestamp, of **any** kind. The runtime state's clock fields must track the feed, and
    // on a live WS session the normal depth event is an incremental batch, which does not set `last_view_` -- the state
    // then reported 0 and `next_boundary_utc` a 1970 time (measured 2026-12-07 16:43Z, the first NES schedule start).
    uint64_t last_event_ts_{0};
    // The local monotonic moment the consumer received the last market event, stamped in the consume lambda beside
    // `last_event_ts_` and never derived from the venue's timestamp: the stale-data guard measures a socket's silence
    // on this clock, not the venue's clock. 0 until the first event.
    uint64_t stale_last_data_steady_ms_{0};
    // The market-data silence guard (A1, ws-only): armed on every received event and ticked at the live feed's 100 ms
    // idle clock. `cfg_.stale_data_timeout_ms` is copied into it at construction; a replay never ticks it.
    StaleDataGuard stale_guard_;
    RegimeState regime_;
    double segment_open_mid_{0.0};
    bool regime_applied_{false};
    // Whether any non-standby row has been in force yet: the first active window of a `--continuous-replay` run is
    // its cold session start, later ones carry the state (see `regime_boundary_action`).
    bool active_seen_{false};

    const AppConfig& cfg_;
    const InstrumentSpec& instrument_;
    Logger& logger_;
    L2OrderBook& book_;
    std::ofstream& orders_out_;
    std::ofstream& trades_out_;
    Strategy& strategy_;
    IMatchingEngine& engine_;
    LiveVenueDriver& live_;
    TickRecorder& recorder_;

    // Per-stage timing is opt-in. The profiler allocates nothing until sampling starts, so a run without
    // --profile-stages pays nothing beyond this construction. The threaded path brackets two of the eight stages
    // on the feed thread and the other six on the consumer, so it needs one profiler per thread.
    StageProfiler stage_profiler_;
    StageProfiler feed_stage_profiler_;
    StageProfiler* profiler_{nullptr};
    bool split_profiler_{false};
    StageProfiler* feed_profiler_{nullptr};

    std::unique_ptr<Portfolio> portfolio_;
    double starting_cash_usd_{0.0};
    std::optional<SessionSnapshot> resumed_;

    // The order leg, above the raw engine. The recorded venue is a replay source; the broker, the order recorder
    // and the gateway are decorators shared by both paths.
    // The book-side queue observer behind `--log-book-queue`: created when the switch is on, fed by the pipeline's
    // own L2 views and trades, read only by the order recorder. Null when the switch is off, which is every run
    // that did not ask for the columns.
    std::unique_ptr<BookQueueState> book_queue_;
    // The V1 observation/shadow state behind `--log-shadow-state`: the queue tracker, the L1 state and the EV/cancel
    // shadow. Created only when the switch is on, fed by the pipeline, read only by the order recorder; null when
    // off, so no hook runs and the record keeps its 19/24-column shape.
    std::unique_ptr<ShadowState> shadow_state_;
    std::unique_ptr<RecordedVenue> recorded_venue_;
    std::unique_ptr<PaperBroker> broker_;
    std::unique_ptr<OrderGateway> gateway_;
    IMatchingEngine* venue_{nullptr};

    std::unique_ptr<Pipeline> pipeline_;
    MarketDataValidationConfig validation_config_;
    MarketDataValidationSummary validation_summary_;
    FundingRateSeries funding_series_;

    CloseOutController* close_out_{nullptr};
    std::unique_ptr<Heartbeat> heartbeat_;
    bool market_event_seen_{false};
    double final_mid_{0.0};

    std::unique_ptr<L2ReplayFeed> feed_;
    std::unique_ptr<ThreadedReplayFeed> threaded_feed_;
};
