#pragma once
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "exchange/execution_report.h"
#include "exchange/matching_engine.h"
#include "exchange/order.h"
#include "common/instrument_spec.h"

// The wire a venue is reached over. This is the seam ADR 0005 turns on: the adapter below is written
// against this interface, so the shape of "an order goes out and a report comes back" is proved by a test
// with a recorder in place of a socket, before any socket exists.
class IVenueTransport
{
  public:
    virtual ~IVenueTransport() = default;

    // False when the frame could not be written. The adapter counts that and does not pretend the order was
    // sent: a silent success on a dead wire is the one failure a demonstration cannot afford.
    virtual bool send(std::string_view frame) = 0;
};

struct LiveVenueConfig
{
    // The adapter's own bound, in orders. The pre-trade pipeline already caps notional, rate and size, and
    // those protect against a strategy's behaviour; this one protects against the adapter and the strategy
    // disagreeing about what was sent. 0 disables it, which is the configuration a test uses.
    uint64_t max_orders{0};
    // The same bound on one order's size, in the instrument's own quantity units. 0 disables it. A reduce-only close
    // is exempt, like the session and rate caps above: a live exit carries the whole position.
    uint64_t max_order_quantity{0};
    // The bound that can be priced: one order's USD notional, computed with `fill_notional_usd` -- the helper
    // the ledger books with -- so the number this refuses is the number the accounting would have recorded.
    // 0 disables it. A count cap says nothing about a strategy that sends few, large orders, and that is the
    // shape a size mistake takes. A reduce-only close is exempt, like the session and rate caps above.
    double max_order_notional_usd{0.0};
    // What that computation needs from the run's instrument: engine units per base unit, and the two fields
    // that turn a price into a USD value per unit. Defaults are the single-unit, price-quoted case.
    uint64_t quantity_scale{1};
    double unit_notional_usd{0.0};
    double multiplier{1.0};
    // How long `query_order` waits for the relay's answer to its `PENDING` request, in milliseconds. The query is
    // the one blocking call this adapter makes, and it exists for a session that has to ask the venue rather than
    // trust its own table: `--snapshot-in` on a live venue. 0 answers from what the channel has already said, which
    // is what a test uses and what a venue with no query endpoint gets.
    uint64_t query_timeout_ms{1500};
    // How many orders this adapter may place in any one second; 0, the default, is off. The session cap above bounds
    // what a whole run may place, which is the wrong shape for a strategy that replaces its quotes: a maker reaches
    // a twenty-order session cap in seconds and then spends the rest of the run being refused -- 383 quotes and 362
    // refusals in one 60 s demo session, whose exposure was whatever those twenty filled. The rate bounds the risk
    // that matters (orders per second) without ending the session's quoting. A close is exempt, like the session cap.
    uint64_t max_orders_per_second{0};
};

struct LiveVenueCounters
{
    uint64_t orders_sent{0};
    uint64_t cancels_sent{0};
    // Refused by this adapter rather than by the pipeline: a cap, the rate bound, or a transport that would not take
    // it. It is the number `rejected_orders` hands the pipeline, so every one of them becomes a terminal rejection
    // rather than an order the strategy goes on believing in.
    uint64_t refused_by_adapter{0};
    // The subset of those the session cap refused. The cap is a session budget and a hard latch, not a refusal the
    // strategy can trade through: the daily report reads this apart from the rate and write failures, and the `[VENUE]`
    // line prints it beside `session_cap_reached` so a latch at exactly the budget is visible with zero refusals.
    uint64_t cap_refused{0};
    // The subset of those the rate bound refused, kept apart because it says something different: the order was
    // well-formed and the venue reachable, it was too soon after the last one. A session cap exhausted says the run
    // is over; a rate refusal says the next window is.
    uint64_t rate_limited{0};
    uint64_t transport_failures{0};
    uint64_t reports_decoded{0};
    // An ending the adapter had already reported for that order. The relay answers a cancel over REST and the
    // private `orders` channel reports the same cancellation, so the engine heard one end twice; the second is
    // dropped here rather than counted as a state-machine fault downstream, where it would also release the
    // order's pending quantity a second time.
    uint64_t duplicate_reports{0};
    // The venue's own rejections and the one class that is a restart artifact (2026-12-10 owner decision, the daily
    // report's split): `venue_rejections` counts the REJECT frames that are not a cancel answer (`51400`), and
    // `client_id_collisions` the `51016` subset -- the new session re-issuing an order id the venue still holds. The
    // report excludes the collision class from its red line and watches the rest.
    uint64_t venue_rejections{0};
    uint64_t client_id_collisions{0};
    // A frame the decoder did not understand. Counted rather than ignored, because a venue's new field must
    // not look like a venue that said nothing.
    uint64_t frames_dropped{0};
    // The two queries a recovery and a reconciliation need. `queries` counts what was sent, `answers` what came
    // back, so a queue with no answer is a failure rather than a silence: `pending_failures` and `equity_failures`
    // are the runs that ended without the number they asked for.
    uint64_t pending_queries{0};
    uint64_t pending_answers{0};
    uint64_t pending_failures{0};
    uint64_t equity_queries{0};
    uint64_t equity_answers{0};
    uint64_t equity_failures{0};
    // The position query, which exists because equity is not quantity: a position the venue closed while the run's
    // report of it was still in flight leaves the account worth the same and the ledger holding something that is no
    // longer there.
    uint64_t position_queries{0};
    uint64_t position_answers{0};
    uint64_t position_failures{0};
    // Phase 3 (stateless Exchange-SSOT start): the instrument-scoped pending query and the position query carrying the
    // venue's mark and average entry. Kept apart from the account-wide `pending_*` and the old `position_*` so an
    // adopted start's reads are countable on their own and the old frames' counters keep their old meaning.
    uint64_t pending_inst_queries{0};
    uint64_t pending_inst_answers{0};
    uint64_t pending_inst_failures{0};
    uint64_t position_full_queries{0};
    uint64_t position_full_answers{0};
    uint64_t position_full_failures{0};
};

// A venue on the other end of a wire. The same decorator shape as `PaperBroker` and `OrderGateway`: the
// pipeline knows only `IMatchingEngine`, so this class is the whole change, and it lives in `src/lines/`
// because it is the layer allowed to know a venue's shapes.
//
// The frames below are this adapter's own protocol, not a venue's JSON. Translating to a venue's message
// shapes is the relay's job -- the layer that already knows them -- so step two of ADR 0005 replaces the
// transport and leaves this file alone.
//
//     out:  ORDER <id> <symbol> <B|S> <price> <qty> <Gtc|Ioc|Fok>      CANCEL <id>
//           CLOSE <id> <symbol> <B|S> <qty>      PENDING               EQUITY
//           PENDING_INST          POSITION_FULL
//     in:   ACK <id> <remaining>   FILL <id> <price> <qty> [<fee_usd>]
//           CANCELED <id> <reason>  REJECT <id> <reason>
//           PENDING <n> <id>...     PENDING unavailable
//           EQUITY <usd>            EQUITY unavailable
//           POSITION <units> <units_per_coin> <coin>   POSITION unavailable
//           PENDING_INST <n> <id>...  PENDING_INST unavailable
//           POSITION_FULL <units> <units_per_coin> <coin> <mark_px> [<avg_px>]   POSITION_FULL unavailable
//
// `PENDING_INST` and `POSITION_FULL` are the Phase 3 additions (pure additions: the old frames keep their exact
// meaning). `PENDING_INST` lists only this instrument's working ids -- `PENDING` stays account-wide and is never read
// as this instrument's list; `POSITION_FULL` carries the old `POSITION` number and convention plus the venue's own
// mark and average entry, which the stateless adopted start needs for its bound and its accounting basis.
//
// `CLOSE` is the end-of-session exit on a live run: a market order with `reduceOnly`, whose units the relay rounds up
// to the venue's contract grid, so a fractional position (0.95 of a contract) is closed by one contract and the venue
// caps it at the position instead of flipping it. It carries no price; the venue's book decides the fill.
//
// The last four are the two questions a long-lived process cannot answer from its own table: which orders the
// venue still holds (`PENDING`, the venue's `orders-pending` list) and what the venue says the account is worth
// (`EQUITY`, its `totalEq`). A `PENDING` answer replaces the set rather than adding to it, so an order that filled
// while nobody was listening leaves it. `unavailable` is an answer and not a silence: the relay's placement
// surface is REST, and a simulated venue has neither list.
//
// The fee on a fill is the venue's own, in USD, positive when the venue took money: the relay reads it from the
// venue's `fillFee` and negates it. Absent, the report carries zero -- a venue that reports no fee is not one this
// adapter may charge for, and the in-process matcher is where a modelled fee comes from.
class LiveVenue : public IMatchingEngine
{
  public:
    explicit LiveVenue(IVenueTransport& transport, LiveVenueConfig config = {})
        : transport_(transport), config_(config)
    {
    }

    void send_order(const exchange::Order& order) override;
    void cancel_order(uint64_t order_id) override;

    // A live venue matches its own orders, so the two calls the in-process engine needs to simulate fills do
    // nothing here. That is the one place this interface mixes "be a market" with "be a venue", and ADR 0005
    // records it as the smell to watch rather than as a reason to widen the interface today.
    void process_bbo(const BboQuote& quote) override { (void)quote; }
    void process_market_trade(const MarketTrade& trade) override { (void)trade; }

    void set_report_callback(ReportCallback cb) override { callback_ = std::move(cb); }

    // A refusal before the wire emits no report, so without this count the pipeline cannot tell a refused order
    // from a resting one: the demo's 60 s session had 37 of its 58 orders refused by `--venue-max-orders`, the
    // strategy went on quoting against all of them, and the venue received a cancel for every one. The pipeline
    // watches this number across a submission and turns the change into a terminal rejection, which is what
    // `IMatchingEngine::rejected_orders` is for.
    uint64_t rejected_orders() const override { return counters_.refused_by_adapter; }

    // Whether the session order budget (`max_orders`) is spent. Latched when the last allowed order is sent, not only
    // when a later order is refused: the pipeline's order loop stops on this before building another submission, so
    // the refusal storm that followed a 4000-order cap (2026-12-16/18) cannot happen again. A close stays exempt.
    bool session_cap_reached() const override { return session_cap_reached_; }

    // The configured session budget, read by the runtime state and the heartbeat beside `orders_sent`.
    uint64_t max_orders() const { return config_.max_orders; }

    // The configured rolling order window (`max_orders_per_second`), read with `counters().rate_limited` so a
    // scheduled standby close can compute the adapter-rate allowance from the run's own facts (`[VENUE]` prints it
    // as `orders_per_second`). 0 means the bound is off; the heartbeat carries it as `venue_orders_per_second`.
    uint64_t max_orders_per_second() const { return config_.max_orders_per_second; }

    // The clock a report is stamped with when the frame carries no time, which is every frame: a venue
    // answers on its own clock and the wire has no field for the run's. A session recorded through this
    // adapter needs the stamp, because `RecordedVenue` releases each answer once the replay's clock passes
    // the timestamp it was recorded with -- and a file whose answers are all due at zero is a file that
    // replays every one of them at the first event, which is not the session that happened. The
    // application points this at the pipeline's market clock; a test leaves it empty, and the timestamp
    // stays zero as it did before the stamp existed.
    void set_report_clock(std::function<uint64_t()> clock) { report_clock_ = std::move(clock); }

    // The adapter's own clock for the rate window, in microseconds. It is a second clock on purpose: the one above
    // is the market's, and this one measures how fast this adapter is placing. A test sets it instead of sleeping a
    // second, which is what makes the bound measurable rather than timing-dependent.
    void set_order_clock(std::function<uint64_t()> clock) { order_clock_ = std::move(clock); }

    // One frame from the venue. Returns false when it was not understood, so the caller can count it.
    bool on_frame(std::string_view frame);

    // Asks the venue which of this adapter's orders are still working, and waits for the answer up to
    // `config_.query_timeout_ms`. The answer is what `query_order` reads. A failure keeps the last list it was given --
    // replacing a set with nothing would be a conclusion nobody reached -- and clears the flag that says the venue has
    // answered about the current question, so `query_order` reports `Unanswered` rather than answering from a list that
    // predates it.
    bool refresh_pending();

    // The same for the account's equity, in USD. False when the venue did not answer; the value is then left as
    // it was, which is why a caller makes this call for its answer rather than for its return value alone.
    bool refresh_equity();
    std::optional<double> venue_equity_usd() const;

    // What the venue says the account holds in this instrument, in engine units and signed; `nullopt` when it did not
    // answer. It is the quantity half of the same question `refresh_equity` answers in money, and it is asked because a
    // run can end holding what the venue has already closed -- measured 2026-11-18: `[WIND-DOWN] residual=-900` against
    // a venue probe reading `pos=0`, with the equity line reporting `ok` because the two accounts were worth the same.
    bool refresh_position();
    std::optional<std::int64_t> venue_position() const;
    // The convention the venue's own answer stated for that number -- engine units per coin and the coin -- or zero
    // and empty when it carried only the number. The caller passes both to `reconcile_position`, which refuses to
    // compare two quantities counted differently rather than printing a break about nothing.
    std::int64_t venue_units_per_coin() const;
    std::string venue_coin() const;

    // Phase 3: the instrument-scoped pending query (`PENDING_INST`) and the full position answer (`POSITION_FULL`).
    // The adopted start asks these, never the account-wide `PENDING`: with two seats on one account its ids would be
    // another seat's orders to cancel. `pending_inst_ids()` is `nullopt` when the venue did not answer -- an empty
    // vector is the venue saying this instrument holds none -- and `refresh_pending_inst` returns false on an
    // `unavailable` answer or a timeout rather than reading "no answer" as "none working".
    bool refresh_pending_inst();
    std::optional<std::vector<uint64_t>> pending_inst_ids() const;
    // The position answer with the venue's own mark and average entry. `mark_px` is required for an adopted start
    // (the bound and the accounting basis); the relay answers `unavailable` when it cannot give one, and this
    // adapter never substitutes a price. `avg_px` is audit only and 0 when the venue reports none.
    struct VenuePositionFull
    {
        std::int64_t units{0};
        std::int64_t units_per_coin{0};
        std::string coin;
        double mark_px{0.0};
        double avg_px{0.0};
    };
    bool refresh_position_full();
    std::optional<VenuePositionFull> venue_position_full() const;

    // Where the wait pumps the transport: the receive thread queues a line rather than applying it, so a caller
    // that blocks has to hand the adapter a way to drain it. The application's pump applies the three query answers
    // (`PENDING`, `EQUITY`, `POSITION`) and leaves reports queued for the pipeline's own drain, so a query asked
    // before the pipeline exists (a resume) cannot book a fill with no callback.
    void set_query_pump(std::function<void()> pump) { query_pump_ = std::move(pump); }

    // A query, not a report: it says whether the venue still holds the order. The answer comes from the last
    // complete `PENDING` answer, which `refresh_pending` replaces; this call never touches the wire, because a
    // caller may be inside the gateway's own walk over its in-flight table and a report arriving there would erase
    // from it. A recovery that has just sent a cancel calls `settle_queries()` before asking again.
    OrderQuery query_order(uint64_t order_id) const override;

    // A venue answers a cancel on its own connection, so a recovery that wants the new state has to wait for it.
    // The in-process engine has nothing to settle, which is why the interface's default is empty.
    void settle_queries() override { (void)refresh_pending(); }

    const LiveVenueCounters& counters() const { return counters_; }

  private:
    IVenueTransport& transport_;
    LiveVenueConfig config_;
    LiveVenueCounters counters_;
    // A terminal latch for this process: the session budget is spent, so no opening order may leave it again. The
    // cap is read at process start, so only a restart re-arms the budget; the latch deliberately does not reset.
    bool session_cap_reached_{false};
    ReportCallback callback_;
    // What the venue echoed back is only the order's id, so everything the accounting reads from a report has
    // to come from the order that was sent: its owner (the pipeline books a fill only for its own), its side (the
    // report's default is Buy, which would turn every sell fill into a buy), and its liquidity role (a Gtc order
    // rests and its fills are maker, an Ioc or Fok order is a taker by definition -- a venue whose Gtc orders can
    // cross on arrival would need the role on the wire, which is the field to add when a venue reports one).
    struct SentOrder
    {
        std::string owner;
        std::string symbol;
        exchange::Side side{exchange::Side::Buy};
        TimeInForce time_in_force{TimeInForce::Gtc};
        // Whether an ending has already been reported for this order. The entry itself is kept to the end of the
        // session -- a fill can follow the report that ended the order -- but the ending is only reported once.
        bool ended{false};
        // What the venue has not filled yet, in engine units, from the size this adapter sent. A fill that
        // completes it ends the order: the venue reports `state: filled` on its `orders` channel and neither relay
        // maps that state to a line, so without this the only thing that ever closed a filled order was a cancel the
        // venue refused.
        uint64_t remaining{0};
    };
    std::unordered_map<uint64_t, SentOrder> sent_;
    std::function<uint64_t()> report_clock_;
    // The times of the orders this adapter placed in the last second, for the rate bound. At most
    // `max_orders_per_second` entries, so it is bounded by the configuration rather than by the session.
    std::deque<uint64_t> recent_orders_;
    std::function<uint64_t()> order_clock_;
    // The venue's own working-order set, and whether it is a complete answer rather than what the channel has
    // happened to say. `complete_` is set only by a `PENDING` list; a submission or a cancel changes the set at the
    // venue, and the recovery refreshes it before the next question.
    mutable std::mutex query_mutex_;
    std::unordered_set<uint64_t> pending_;
    bool pending_complete_{false};
    // Whether the venue's last reply about that set was a list rather than `unavailable`, and whether a refresh
    // succeeded: `query_order` answers only from a list this client was actually given, and reports `Unanswered`
    // otherwise. That is the difference between "the venue says it is gone" and "nobody has said" -- a recovery that
    // confuses them starts a session on top of orders nobody has looked at.
    bool pending_available_{false};
    // Each answer bumps its generation, so a wait can tell a fresh answer from the one it already had. `unavailable`
    // bumps it too: it is an answer, and the caller should stop waiting for one that will not come.
    uint64_t pending_generation_{0};
    uint64_t equity_generation_{0};
    std::optional<double> venue_equity_usd_;
    // The last position the venue reported, in engine units, and the generation of that answer. Reset when the venue
    // answers `unavailable`, because a value kept from an earlier answer would read as a fresh one.
    uint64_t position_generation_{0};
    std::optional<std::int64_t> venue_position_units_;
    // What that number is counted in, from the same answer: engine units per coin, and the coin. Zero and empty when
    // the answer carried only the number, which is an older relay and makes the quantity incomparable.
    std::int64_t venue_units_per_coin_{0};
    std::string venue_coin_;
    std::function<void()> query_pump_;
    // Phase 3 state, deliberately separate from the old `pending_*` / `position_*`: an instrument-scoped list can
    // never be confused with the account-wide one, and the full position answer is its own snapshot with its own
    // generation. `unavailable` clears the value and bumps the generation, as it does for the old frames.
    std::unordered_set<uint64_t> pending_inst_;
    bool pending_inst_available_{false};
    uint64_t pending_inst_generation_{0};
    bool position_full_available_{false};
    uint64_t position_full_generation_{0};
    std::int64_t position_full_units_{0};
    std::int64_t position_full_units_per_coin_{0};
    std::string position_full_coin_;
    double position_full_mark_{0.0};
    double position_full_avg_{0.0};
};
