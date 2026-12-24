#pragma once
#include <cctype>
#include <cstddef>
#include <functional>
#include <list>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/types.h"
#include "common/instrument_spec.h"
#include "execution_report.h"
#include "common/market_event.h"
#include "order.h"
#include "queue_model.h"

// Every draw in QueueModel::Lumpy comes from a generator seeded with the date of the recorded window,
// so a lumpy run is reproducible by default. A different seed is a replication of the same model
// rather than a different model, which is why the number worth reporting is the spread across seeds.
inline constexpr uint64_t kDefaultQueueSeed = 20200401;

struct FeeSchedule
{
    double maker_rate{0.0};
    double taker_rate{0.0};
    uint64_t quantity_scale{1};
    // See InstrumentSpec::unit_notional_usd. 0 falls back to the traded price, which is correct
    // for spot style instruments. It must be set for contracts with a fixed USD face value,
    // otherwise the fee is charged on the base asset price instead of on the contract value.
    double unit_notional_usd{0.0};
    // See InstrumentSpec::multiplier: USD value of one price unit in one quantity unit. 1, the default, is
    // every instrument whose unit is worth its price, and a future with a contract multiplier sets its own.
    double multiplier{1.0};
    // See InstrumentSpec::fee_per_share: a commission per unit on top of the rates, which is how a US equity
    // fill is priced. 0, the default, leaves every schedule that existed before the equity entry unchanged.
    double fee_per_share{0.0};
    // See InstrumentSpec for the four share schedule terms below them: a floor per order, a fee on the
    // proceeds of a sale, per-share fees on every execution, and the venue's credit for adding liquidity.
    // All zero by default, so a schedule that does not set them is priced exactly as it was before.
    double min_commission_per_order{0.0};
    double regulatory_fee_rate{0.0};
    double clearing_fee_per_share{0.0};
    double audit_fee_per_share{0.0};
    double maker_rebate_per_share{0.0};
};

// The venue's fee schedule for an instrument, in one place, because a term that is added to the instrument
// and forgotten at a construction site prices a run at zero while the mode line reports the term as set: that
// is what happened to these four share schedule terms on their first day, and one function is what stops it
// happening again. Every caller that builds an engine from an instrument uses this rather than listing fields.
inline FeeSchedule fee_schedule_of(const InstrumentSpec& instrument)
{
    return FeeSchedule{.maker_rate = instrument.maker_fee_rate,
                       .taker_rate = instrument.taker_fee_rate,
                       .quantity_scale = instrument.quantity_scale,
                       .unit_notional_usd = instrument.unit_notional_usd,
                       .multiplier = instrument.multiplier,
                       .fee_per_share = instrument.fee_per_share,
                       .min_commission_per_order = instrument.min_commission_per_order,
                       .regulatory_fee_rate = instrument.regulatory_fee_rate,
                       .clearing_fee_per_share = instrument.clearing_fee_per_share,
                       .audit_fee_per_share = instrument.audit_fee_per_share,
                       .maker_rebate_per_share = instrument.maker_rebate_per_share};
}

struct PriceLevel
{
    std::list<exchange::Order> orders;
    uint64_t external_queue_ahead{0};
};

// Everything the engine is told that is not the instrument. These were nine positional arguments, and the
// middle six of them were a queue model, that model's two knobs and the two latencies: a call site reading
// `0.1, {}, 0, QueueModel::ProRata, 1, kDefaultQueueSeed, 0.0, 7` has to be counted rather than read, and the
// `7` is `order_latency_us`. That is the same decision `StrategyFactoryConfig` already carries, applied to the
// last constructor that had not had it -- and the reason it is worth doing is the 34 call sites: the ones
// that only set the tick size and the schedule are unaffected by this being a struct, and the ones that set
// a knob say which knob.
//
// What each field means is documented where it is used, on the member it initialises.
struct MatchingEngineConfig
{
    uint64_t cancel_delay_events{0};
    QueueModel queue_model{QueueModel::ProRata};
    uint64_t queue_lump_chunks{1};
    uint64_t queue_seed{kDefaultQueueSeed};
    double arrival_share{1.0};
    uint64_t order_latency_us{0};
    uint64_t cancel_latency_us{0};
    uint64_t lot_size{1};
    uint64_t min_order_quantity{1};
    // The share of the displayed best size an aggressive order may take in one external-BBO fill. 1.0 is
    // off; a smaller value keeps a replay from consuming more liquidity than the book actually showed. It is
    // a capacity cap, not a price-impact model: the execution price is still the displayed touch.
    double participation_limit{1.0};
};

struct MEOrderBook
{
    std::map<PriceTick, PriceLevel, std::greater<PriceTick>> bids;  // Highest price first.
    std::map<PriceTick, PriceLevel> asks;                           // Lowest price first.
};

// What a query can learn about an order that has not produced a terminal report. A venue can only say
// whether it still holds the order: a filled or cancelled order is gone, and no local state can recover a
// report that was lost. The distinction is what makes a timeout reconcilable without inventing a terminal
// state.
enum class OrderQuery : uint8_t
{
    // The venue answered that it no longer holds the order. It cannot say whether that is a fill or a cancel, which is
    // why a recovery counts this bucket rather than interpreting it.
    Unknown = 0,
    Working,
    // The venue did not answer at all. Kept apart from `Unknown` because a recovery that reads "could not ask" as "gone"
    // starts a session on top of orders nobody has looked at: measured 2026-11-21, a `PENDING unavailable` reply from the
    // relay would have counted every inherited order as gone.
    Unanswered
};

// One displayed level of the external book, best first: the price and the size the feed shows there. An aggressive
// order walks these levels in order, so the fill pays the depth it consumes rather than the touch price for any size --
// the conservative taker model. A padding slot the feed carries with size 0 is not liquidity and is dropped by the
// reader, not walked here.
struct ExternalLevel
{
    double price{0.0};
    uint64_t quantity{0};
};

// One side's displayed ladder, best first: what `process_l2_depth` stores and the aggressive path walks. Refreshed on
// every market view, so it describes the book the order is being submitted into rather than a stale copy. `consumed` is
// what the aggressive path has already taken from the level since the feed last *grew* it: the feed does not know about
// our simulated fills, so a level whose size is unchanged is not replenished, and the available size is
// `displayed - consumed`. Without that, every view would read the same displayed size and the taker would trade the same
// liquidity again and again -- measured 2026-12-12 on the deep UP days, where the repeated consumption turned a
// 0.5-second replay into a many-minute one.
struct ExternalLadder
{
    struct Level
    {
        double price{0.0};
        uint64_t displayed{0};
        uint64_t consumed{0};
        uint64_t available() const
        {
            return displayed > consumed ? displayed - consumed : 0;
        }
    };
    std::vector<Level> bids;
    std::vector<Level> asks;
};

class IMatchingEngine
{
   public:
    using ReportCallback = std::function<void(const ExecutionReport&)>;
    virtual ~IMatchingEngine() = default;

    virtual void send_order(const exchange::Order& order) = 0;
    // Delivers one order that is still in flight, at the book the engine holds now, ignoring its arrival time.
    // The end-of-feed close-out is the caller (see Pipeline::close_out): the tape's last event leaves no later clock
    // to advance the order with, and an order still in flight past the tape is a position the live venue would already
    // have filled. False when the id is not in flight (already delivered or unknown), which is every engine that
    // delivers synchronously.
    virtual bool deliver_pending_order(uint64_t /*order_id*/) { return false; }
    virtual void process_bbo(const BboQuote& quote) = 0;
    virtual void process_l2_top(const BboQuote& quote)
    {
        process_bbo(quote);
    }
    // The displayed ladder behind the touching quote, best first. The default hands the quote to `process_l2_top`, so an
    // engine that only knows the touch behaves exactly as it did before the ladder existed; the in-process matcher
    // overrides it and fills an aggressive order down the levels (the conservative taker model, see the .cpp).
    virtual void process_l2_depth(const BboQuote& quote, const ExternalLevel* bids, std::size_t bid_count,
                                  const ExternalLevel* asks, std::size_t ask_count)
    {
        (void)bids;
        (void)bid_count;
        (void)asks;
        (void)ask_count;
        process_l2_top(quote);
    }
    virtual void process_market_trade(const MarketTrade& trade) = 0;
    virtual void cancel_order(uint64_t order_id) = 0;
    virtual void set_report_callback(ReportCallback cb) = 0;
    virtual uint64_t queue_ahead_consumed() const
    {
        return 0;
    }
    virtual uint64_t queue_ahead_consumed(Side side) const
    {
        (void)side;
        return 0;
    }

    virtual uint64_t queue_ahead_levels_cleared(Side side) const
    {
        (void)side;
        return 0;
    }
    virtual uint64_t queue_ahead_from_quantity_changes(Side side) const
    {
        (void)side;
        return 0;
    }

    // The queue standing in front of a resting order at this price, which is the same number the engine
    // matches against when a trade arrives. It is the order's wait rather than a property of the price:
    // the field is written when an order of ours joins the level or when the touch moves to it, so a
    // level we are not in reports zero. Exposed so the pipeline can show one order's wait rather than
    // only its outcome, because a fill is decided by a queue and not by a price.
    virtual uint64_t queue_ahead_at(const std::string& symbol, Side side, double price) const
    {
        (void)symbol;
        (void)side;
        (void)price;
        return 0;
    }

    // Orders the engine refused. A refusal produces no execution report, so without this count a rejected
    // order is indistinguishable from an accepted one from the caller's side.
    virtual uint64_t rejected_orders() const
    {
        return 0;
    }

    // Whether the venue's own session order budget is spent. A session cap is a ceiling rather than a refusal the
    // strategy can trade through: a live adapter latches this the moment the budget is spent, so the pipeline stops
    // building and recording opening orders instead of turning every later quote into a local refusal. False for
    // every engine without such a budget (the in-process matcher, a recording).
    virtual bool session_cap_reached() const
    {
        return false;
    }

    // A query, not a report: it says whether the venue still holds the order. It is the reconciliation step
    // a timeout needs; it must never be used to synthesize a fill or a cancel.
    virtual OrderQuery query_order(uint64_t order_id) const
    {
        (void)order_id;
        return OrderQuery::Unknown;
    }

    // What a venue with an asynchronous answer has to settle before the next question means anything: a REST
    // cancel's confirmation, or a bulk query's reply, arrives on the same socket as the reports. The in-process
    // engine answers inside `cancel_order`, so this is empty and a recovery's second query reads the new state
    // without a wait. A live venue overrides it to drain its own answer.
    virtual void settle_queries() {}

    // An order moved in place, and whether this engine can. The default is "cannot", and the pipeline then sends the
    // cancel the amend replaced: an engine that has no amend must cost a strategy that asks nothing. Only the
    // in-process matcher below overrides it: `LiveVenue`, `RecordedVenue`, `PaperBroker`, `RecordingEngine` and
    // `OrderGateway` do not forward `supports_amend`/`amend_order`, so a live, recorded, paper or gateway run takes the
    // cancel fallback -- the only OKX amend traffic is `tools/live/okx_probe.py` (demo), and no live profile sets an
    // amend flag. The three amend flags the strategies read (`--amend-instead-of-cancel`, `--amend-deadband-ticks`,
    // `--amend-on-toxicity`) are price-only repricing and never send a size decrease. Measured 2026-12-19: a demo probe
    // put a price change at 83.2 ms p50 against cancel-and-place's 163.1; the FIFO priority a same-price size decrease
    // may retain is documented only for OKX's Exchange OS product, not for CEX v5.
    virtual bool supports_amend() const { return false; }
    virtual void amend_order(uint64_t order_id, double price, uint64_t quantity)
    {
        (void)order_id;
        (void)price;
        (void)quantity;
    }
};

// The engine keys every per-symbol map by this id rather than by the symbol string. A run touches
// one or two symbols millions of times, and hashing a thirteen character symbol on each state
// touch costs more than the bookkeeping it guards: the L2 replay reaches about nine of these maps
// per incremental batch, all with the same symbol. The registry hands out an id the first time a
// symbol appears and keeps it for the life of the engine, so the ids the maps hold stay valid.
using SymbolId = uint32_t;

// Returned by find_symbol for a symbol the engine has never seen.
inline constexpr SymbolId kUnknownSymbol = 0;

class MatchingEngine : public IMatchingEngine
{
   public:
    using ReportCallback = std::function<void(const ExecutionReport&)>;

    explicit MatchingEngine(double tick_size = PRICE_TICK_SIZE, FeeSchedule fee_schedule = {},
                             MatchingEngineConfig config = {})
                : tick_size_(tick_size),
                    fee_schedule_(fee_schedule),
                    queue_ahead_model_(config.queue_model, config.queue_lump_chunks,
                                       config.queue_seed),
                    arrival_share_(config.arrival_share < 0.0 ? 0.0
                                                              : config.arrival_share > 1.0
                                                                    ? 1.0
                                                                    : config.arrival_share),
                    order_latency_us_(config.order_latency_us),
                    cancel_latency_us_(config.cancel_latency_us),
                    cancel_delay_events_(config.cancel_delay_events),
                    lot_size_(config.lot_size == 0 ? 1 : config.lot_size),
                    min_order_quantity_(config.min_order_quantity == 0 ? 1
                                                                      : config.min_order_quantity),
                    participation_limit_(config.participation_limit <= 0.0
                                             ? 0.0
                                             : config.participation_limit >= 1.0
                                                   ? 1.0
                                                   : config.participation_limit)
    {
    }

    void send_order(const exchange::Order& order) override;
    // Delivers one in-flight order at the current book now; the latency decides when an order exists, and this is the
    // one place the tape's end leaves no clock to reach that moment (see Pipeline::close_out's deliver_at_end).
    bool deliver_pending_order(uint64_t order_id) override;
    void process_bbo(const BboQuote& quote) override;
    void process_l2_top(const BboQuote& quote) override;
    void process_l2_depth(const BboQuote& quote, const ExternalLevel* bids, std::size_t bid_count,
                          const ExternalLevel* asks, std::size_t ask_count) override;
    void process_market_trade(const MarketTrade& trade) override;
    void cancel_order(uint64_t order_id) override;
    // This engine can amend, and this is where the amend's price is paid as well as saved: the order keeps its id and
    // never leaves the book as a cancel, but a price change or a size increase lands at the back of the level it moves
    // to, so an amended quote is a new queue position at a better price rather than the old position kept. A same-price
    // size decrease is the one amend that keeps its place.
    bool supports_amend() const override { return true; }
    void amend_order(uint64_t order_id, double price, uint64_t quantity) override;

    // Counts a refusal and says why, on stderr, because a refusal emits no report.
    void reject_order(const exchange::Order& order, const char* reason);

    uint64_t queue_ahead_consumed() const override
    {
        return queue_ahead_consumed_;
    }

    uint64_t queue_ahead_consumed(Side side) const override
    {
        return side == Side::Buy ? buy_queue_ahead_consumed_ : sell_queue_ahead_consumed_;
    }

    uint64_t queue_ahead_levels_cleared(Side side) const override
    {
        return side == Side::Buy ? buy_queue_ahead_cleared_ : sell_queue_ahead_cleared_;
    }

    uint64_t queue_ahead_from_quantity_changes(Side side) const override
    {
        return side == Side::Buy ? buy_queue_from_quantity_changes_
                                 : sell_queue_from_quantity_changes_;
    }

    // Orders the engine refused, and the reason it keeps the count. A refusal used to be a silent return,
    // so a strategy that believed it was quoting had nothing resting and nothing told it otherwise. The
    // count is what the tests assert on, and every refusal also writes one line to stderr.
    uint64_t rejected_orders() const override
    {
        return rejected_orders_;
    }

    // The aggressive path's own counters: how much it filled and in how many prints. A run reads them to say which
    // path a fill came from -- the passive queue or the taker walk -- without deriving it from the reports.
    uint64_t external_taker_quantity() const
    {
        return external_taker_quantity_;
    }
    uint64_t external_taker_fills() const
    {
        return external_taker_fills_;
    }

    OrderQuery query_order(uint64_t order_id) const override
    {
        return order_index_.contains(order_id) ? OrderQuery::Working : OrderQuery::Unknown;
    }

    uint64_t queue_ahead_at(const std::string& symbol, Side side, double price) const override;

    // A rejected order used to disappear without a trace: the caller was told nothing, so a strategy that
    // believed it had a quote resting had none, and the instrument's own minimum quantity was never
    // enforced because the engine had never been given it. Every refusal is now counted and printed.
    void set_report_callback(ReportCallback cb) override
    {
        report_cb_ = std::move(cb);
    }

   private:
    static std::string normalize_owner(const std::string& owner)
    {
        std::string normalized;
        normalized.reserve(owner.size());
        for (unsigned char ch : owner)
        {
            if (!std::isspace(ch)) normalized.push_back(static_cast<char>(std::tolower(ch)));
        }
        return normalized;
    }

    bool is_self_trade(const exchange::Order& resting, const exchange::Order& incoming) const
    {
        if (resting.owner.empty() || incoming.owner.empty()) return false;
        return normalize_owner(resting.owner) == normalize_owner(incoming.owner);
    }

    // A quote that fails this check invalidates the stored BBO for its symbol rather than replacing
    // it, so every entry point has to agree on it.
    static bool is_usable_quote(const BboQuote& quote)
    {
        return !quote.symbol.empty() && quote.bid_price > 0.0 && quote.ask_price > 0.0 &&
               quote.bid_price <= quote.ask_price;
    }

    // The id for `symbol`, interning the name on first sight. This used to be a registry owned by the engine; the
    // intern table behind `SymbolName` is the same idea one level down, so both sides of the hand-off agree on one id
    // space and neither hashes a name the other already hashed.
    static SymbolId symbol_id(const SymbolName& symbol) { return symbol.id(); }

    uint64_t rejected_orders_{0};

    // The id for `symbol`, or kUnknownSymbol for a name that was never interned. Used where the symbol is only being
    // looked up, so a refused event does not intern a name the engine will never use.
    static SymbolId find_symbol(const SymbolName& symbol) { return symbol.id(); }

    // The body of process_bbo, with the symbol already resolved.
    void process_bbo_for(SymbolId id, const BboQuote& quote);
    // The external touch and its displayed size, if this order crosses it. Both the real fill and the FOK
    // pre-check use this one predicate, so a cap or a crossing rule cannot be changed in only one of them.
    bool external_touch(const exchange::Order& order, SymbolId id, double& execution_price,
                        uint64_t& displayed_quantity) const;
    uint64_t capped_external_quantity(uint64_t displayed_quantity) const;
    void match_external_bbo(SymbolId id, exchange::Order& order);
    // The taker walk: fill down `ladder`'s levels on the order's opposite side, at most `participation_limit_` of each
    // displayed level, and charge the taker fee through `report_trade`. A limit order stops at its own price; a market
    // order has none and takes what the ladder shows.
    void match_external_ladder(SymbolId id, exchange::Order& order, ExternalLadder& ladder);
    // The same displayed size also waits in the queue model's `external_queue_ahead` at that price; consuming it here
    // keeps a later passive fill from trading the same liquidity twice.
    void consume_displayed(SymbolId id, exchange::Side taker_side, double price, uint64_t quantity);
    // What an order could trade immediately, used to decide FOK before any fill is applied. The external
    // term is capped by participation_limit_; the internal term is the resting book inside the limit price
    // and stops at a self-trade, because the matcher would refuse to cross it.
    uint64_t external_available(const exchange::Order& order, SymbolId id) const;
    uint64_t internal_available(const MEOrderBook& book, const exchange::Order& order) const;
    void cancel_order_immediate(uint64_t order_id);
    void apply_pending_cancels();
    uint64_t displayed_quantity_ahead(const exchange::Order& order) const;
    void process_market_order(SymbolId id, const std::string& symbol, Side side, double price,
                              uint64_t quantity, uint64_t ts);
    // Returns the quantity still unfilled. A good-till-cancelled order with a positive return rests it; an
    // immediate order is cancelled by send_order_now instead.
    uint64_t match(MEOrderBook& book, const exchange::Order& incoming, bool rest_incoming);
    // One side of the book. The two sides have the same price-time rules, queue counters and report order;
    // keeping them in one routine is what stops a change from being made on the buy side only.
    void match_side(MEOrderBook& book, exchange::Order& order, bool rest_incoming, bool buy_side);
    void report_trade(const exchange::Order& order, double price, uint64_t quantity,
                      LiquidityRole liquidity_role, uint64_t ts, uint64_t queue_ahead = 0);
    void report(const ExecutionReport& rpt)
    {
        if (report_cb_) report_cb_(rpt);
    }

    std::unordered_map<SymbolId, ExternalLadder> external_ladder_;
    uint64_t external_taker_quantity_{0};
    uint64_t external_taker_fills_{0};

    std::unordered_map<SymbolId, MEOrderBook> books_;
    std::unordered_map<SymbolId, BboQuote> external_bbo_;
    std::unordered_map<SymbolId, uint64_t> last_bid_trade_ts_;
    std::unordered_map<SymbolId, uint64_t> last_ask_trade_ts_;
    std::unordered_map<SymbolId, BboQuote> l2_top_bbo_;
    std::unordered_set<SymbolId> queue_ahead_ids_;
    std::unordered_map<uint64_t, exchange::Order*> order_index_;
    ReportCallback report_cb_;
    double tick_size_;
    FeeSchedule fee_schedule_;
    uint64_t queue_ahead_consumed_{0};
    uint64_t buy_queue_ahead_consumed_{0};
    uint64_t sell_queue_ahead_consumed_{0};
    uint64_t buy_queue_ahead_cleared_{0};
    uint64_t sell_queue_ahead_cleared_{0};
    uint64_t buy_queue_from_quantity_changes_{0};
    uint64_t sell_queue_from_quantity_changes_{0};
    // The share of a level's displayed size that a newly arriving order starts behind: alpha in
    // Q0 = alpha * D0, so q starts at alpha. 1.0 is what a FIFO venue does at the moment the order
    // joins, since a new order is always last, and 0.0 would mean starting at the front. It is a knob
    // because of where the arithmetic leaves the uncertainty: the amount a decrease removes from the
    // queue ahead is r * q, so at q = 1 the placement of the cancellations does not matter at all and
    // every model but the conservative one removes the whole decrease. The arrival share, not the queue
    // model, is therefore what sets the headline fill count, and the models only separate once q < 1.
    uint64_t scale_arrival(uint64_t displayed) const;
    // Delivers every order whose one-way latency has expired, in the order the exchange clock reaches
    // them. With zero latency there is nothing in flight and this costs one empty check per event.
    void advance_to(uint64_t ts);
    void send_order_now(const exchange::Order& order);

    // The queue model's arithmetic, which `process_bbo_for` applies to a level. It was a lambda in that
    // method; it is a named component because the four models are a documented mechanism, and because the
    // difference between them was otherwise visible only to a reader of that method.
    QueueAheadModel queue_ahead_model_{QueueModel::ProRata, 1, kDefaultQueueSeed};
    double arrival_share_{1.0};
    // Orders do not exist in the book until the exchange has had them for this long, measured on the
    // clock the market events carry. Zero is a synchronous engine, which is what every recorded run
    // uses; anything else is the one part of the order lifecycle that a replay can model directly, and
    // the reason the project can measure what being slow costs rather than only asserting that it does.
    uint64_t order_latency_us_{0};
    // The other half of the order lifecycle, and the half that costs a market maker money: a quote that
    // arrives late is merely stale, but a cancel that arrives late leaves the quote standing through
    // whatever the market did in the meantime. Cancels are due when both the event count and the clock
    // say so, so the original event-counted delay keeps working underneath this one.
    uint64_t cancel_latency_us_{0};
    // The last market event's timestamp, which is also the moment a strategy's decision was taken, because a strategy
    // only ever acts on a market event. Named for the clock it is in rather than for microseconds: it was `now_us_`
    // until 2026-11-29, and the name matched a comment that was true of one data source and false of the other.
    uint64_t now_ts_{0};
    std::vector<std::pair<uint64_t, exchange::Order>> in_flight_orders_;
    // The same orders, by id. The queue is ordered by delivery and is popped once per event; a cancel arrives
    // once per refresh, so the question "has the venue received this order yet" has to be a lookup rather than
    // a scan. This is the table `cancel_order` reads to tell "the venue holds it" from "the venue will hold it".
    std::unordered_set<uint64_t> in_flight_ids_;
    uint64_t event_counter_{0};
    struct PendingCancel
    {
        uint64_t due_event{0};
        uint64_t due_time{0};
    };
    std::unordered_map<uint64_t, PendingCancel> pending_cancels_;
    uint64_t cancel_delay_events_{0};
    // The instrument's order constraints, which every venue has and which this engine did not enforce until
    // it was given them: a quantity below the minimum or off the lot grid is not a tradeable order anywhere.
    uint64_t lot_size_{1};
    uint64_t min_order_quantity_{1};
    // Applied only in match_external_bbo: the internal book is already a finite queue, while the external
    // best size is a display that a large order should not consume in one print.
    double participation_limit_{1.0};
};
