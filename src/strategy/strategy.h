#pragma once
#include <cstddef>
#include "strategy/maker/regime_mode.h"
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "common/types.h"
#include "exchange/execution_report.h"
#include "common/market_event.h"
#include "orderbook/l2_market_view.h"
#include "orderbook/top_of_book.h"

namespace toyquant::calib
{
class CalibOracle;
}
class ShadowState;

struct StrategyOrder
{
    Side side = Side::Unknown;
    std::string symbol;
    double price = 0.0;
    uint64_t quantity = 0;
    uint64_t order_id = 0;
    // The strategy can ask for an immediate order without knowing how the pipeline or venue represent it.
    // A good-till-cancelled order is the default, so existing strategy code and recorded runs are unchanged.
    TimeInForce time_in_force{TimeInForce::Gtc};
    // Add-liquidity-only, which the venue enforces by cancelling instead of trading. A strategy may ask for it, and
    // a run may impose it on every order the way `--time-in-force` does; false is the behaviour every recorded run
    // had.
    bool post_only{false};
    // A close rather than a quote: the venue's size is rounded up to its contract grid and the request carries
    // `reduceOnly`, so a fractional position (0.95 of a contract) is closed by one contract and the venue caps the
    // order at the position instead of flipping it. The end-of-session close sets this on a live run only; a replay's
    // close keeps the limit behaviour every recorded number was taken with.
    bool reduce_only{false};
    // Which quote layer the order is: 1 is the primary, 2..N are the extra passive layers behind it. The default is
    // the primary, so an exit, a flatten or a depth-ladder rung carries 1 and the attribution reads "clip 1" as the
    // paying rung apart from the added layers.
    uint64_t clip{1};

    StrategyOrder() = default;

    StrategyOrder(Side s, const std::string& sym, double p, uint64_t qty, uint64_t id,
                  TimeInForce tif = TimeInForce::Gtc)
        : side(s), symbol(sym), price(p), quantity(qty), order_id(id), time_in_force(tif)
    {
    }
};

// What a passive fill at a given distance from the midpoint has actually cost, in ticks per unit, measured
// from our own resolved fills. It is the second term a quote has to cover — a fee is a schedule, but whether
// being passive at three ticks from the mid loses money is a fact about this window — and it can only come
// from the pipeline, because a strategy never sees the midpoint after a fill. Negative means the fills at that
// distance have lost money. `samples` is how many fills have resolved, which is what lets the gate wait until
// it knows something before it tightens.
struct MarkoutEstimate
{
    double buy_near_ticks{0.0};   // a passive buy within one tick of the midpoint
    double buy_far_ticks{0.0};    // a passive buy at least a tick away
    double sell_near_ticks{0.0};
    double sell_far_ticks{0.0};
    uint64_t samples{0};
};

// What a strategy knows about its own order flow. Execution quality is deliberately not here: the
// pipeline sees every report and every event, so it computes edge, markout, quote lifetime and
// inventory once, in ExecutionQualityMetrics, and prints them in [EXECUTION]. A second copy owned by
// the strategy could only disagree with it, and it did: [STRATEGY_METRICS] printed captured_edge=0
// and max_abs_inventory=0 beside an [EXECUTION] line that said 1.25 and 10 in the same run, because
// the L2 strategies never filled those fields and only the legacy L1 maker did, from its own mid.
struct StrategyMetrics
{
    uint64_t submitted_quantity{0};
    uint64_t filled_quantity{0};
    uint64_t fill_count{0};
    uint64_t cancel_count{0};
    uint64_t quote_count{0};
    double fees_paid{0.0};
    uint64_t price_refresh_count{0};
    uint64_t age_refresh_count{0};
    // The live maker's halt counters: `risk_pause_count` counts the pauses that pulled working quotes (the speed halt
    // and the jump cooldown combined), while `jump_pauses` isolates the jump cooldown's triggers, which arm even when
    // no quote is working and so are not a subset of the aggregate. Both stay zero on a strategy that runs neither.
    uint64_t risk_pause_count{0};
    uint64_t jump_pauses{0};
    // Sides the advance debounce held back because the fair price had not been still for its window (the base
    // maker's asymmetric refresh, 40 s on the live profiles; zero unless a run names `--advance-debounce-ms`).
    uint64_t advance_skips{0};
    // The decision layer's refusals, owned by the strategy because it is the thing that decided.
    uint64_t edge_gate_skips{0};
    uint64_t min_spread_skips{0};
    uint64_t buy_queue_consumed{0};
    uint64_t sell_queue_consumed{0};
    uint64_t buy_fill_count{0};
    uint64_t sell_fill_count{0};
    uint64_t buy_quote_count{0};
    uint64_t sell_quote_count{0};
    // The toxicity switch's two branches, counted by the maker that owns the state: how many refreshes went out as an
    // amendment and how many as the cancel path. Without them a switch whose state never fires reads exactly like a
    // switch that does nothing, which is the defect the amend's first arm had already been caught by once.
    uint64_t toxicity_amends{0};
    uint64_t toxicity_refreshes{0};
    // The #4 depth-depletion retreat's per-side arming counts (the v2 plan's P0.1): a live canary reads the retreat's
    // rate from these instead of inferring it from the order stream. Zero on every strategy that does not run it.
    uint64_t depth_depletion_triggers_bid{0};
    uint64_t depth_depletion_triggers_ask{0};
    // The ML toxicity gate's per-side arming counts (the M2 line, replay-only): a replay reads the gate's rate from
    // these instead of inferring it from the order stream; zero on every run with the gate off.
    uint64_t ml_toxicity_triggers_bid{0};
    uint64_t ml_toxicity_triggers_ask{0};
    // The P1-1a closing-side give and P1-1b cancel-adds latches (replay-only, default off): latch activations, active
    // views and the adding-side working orders present at a 1b activation. They print in [STRATEGY_METRICS] only when
    // the corresponding flag is on, so a run that names neither keeps the recorded line character for character.
    uint64_t close_give_events{0};
    uint64_t close_give_views{0};
    uint64_t cancel_adds_events{0};
    uint64_t cancel_adds_views{0};
    uint64_t cancel_adds_orders{0};
    bool close_give_enabled{false};
    bool cancel_adds_enabled{false};
    bool available{false};

    std::string to_log_string() const
    {
        const double fill_rate =
            submitted_quantity == 0
                ? 0.0
                : static_cast<double>(filled_quantity) / static_cast<double>(submitted_quantity);
        std::ostringstream stream;
        stream << "submitted_quantity=" << submitted_quantity
               << " filled_quantity=" << filled_quantity << " fill_rate=" << fill_rate
               << " fill_count=" << fill_count << " cancel_count=" << cancel_count
               << " quote_count=" << quote_count << " fees_paid=" << fees_paid
               << " price_refresh_count=" << price_refresh_count
               << " age_refresh_count=" << age_refresh_count
               << " risk_pause_count=" << risk_pause_count
               << " edge_gate_skips=" << edge_gate_skips
               << " min_spread_skips=" << min_spread_skips;
        stream << " buy_queue_consumed=" << buy_queue_consumed
               << " sell_queue_consumed=" << sell_queue_consumed
               << " buy_fill_count=" << buy_fill_count
               << " sell_fill_count=" << sell_fill_count
               << " buy_quote_count=" << buy_quote_count
               << " sell_quote_count=" << sell_quote_count
               << " toxicity_amends=" << toxicity_amends
               << " toxicity_refreshes=" << toxicity_refreshes
               << " depth_depletion_triggers_bid=" << depth_depletion_triggers_bid
               << " depth_depletion_triggers_ask=" << depth_depletion_triggers_ask
               << " ml_toxicity_triggers_bid=" << ml_toxicity_triggers_bid
               << " ml_toxicity_triggers_ask=" << ml_toxicity_triggers_ask
               << " jump_pauses=" << jump_pauses
               << " advance_skips=" << advance_skips;
        // Only the arm that names the flag prints its counters: the default-off line stays exactly as recorded.
        if (close_give_enabled)
            stream << " close_give_events=" << close_give_events
                   << " close_give_views=" << close_give_views;
        if (cancel_adds_enabled)
            stream << " cancel_adds_events=" << cancel_adds_events
                   << " cancel_adds_views=" << cancel_adds_views
                   << " cancel_adds_orders=" << cancel_adds_orders;
        return stream.str();
    }
};

// The ids a strategy has submitted, kept for the whole session rather than only while the order works.
//
// An order's entry has to outlive the report that ends it. A live venue answers a cancel for an order it has
// already filled with `sCode 51400`, which the adapter reports as a `Rejected`, and the fill that made the order
// unfillable arrives after it. A strategy that forgot the id at the rejection booked the cancel and dropped the
// fill: the account kept the position and the strategy did not, and the demo's close read
// `strategy_net_position=20000` against a flat account while every other number was right. `open_orders` stays
// the working set, because that is what `cancel_requests` and `working_order_count` mean; this answers only
// "was this fill mine". The bound is one id per order a session submits, the same bound the live adapter keeps
// for its own attribution.
class SubmittedOrders
{
   public:
    void note(uint64_t order_id) { ids_.insert(order_id); }

    bool knows(uint64_t order_id) const { return ids_.count(order_id) != 0; }

   private:
    std::unordered_set<uint64_t> ids_;
};

enum class KillMode : uint8_t
{
    None,
    // The loss latch's reduce-only halt: the opening side is silent, a closing side keeps quoting (clamped to the
    // carried position) and the moment the position is flat everything is cancelled and the strategy stays silent.
    ReduceOnly
};

// Phase 2 (lane B, V2 §3.2): the hot-config subset a strategy reads per view. The session builds it from the
// validated v2 sidecar (or the startup flags) and hands it down at the safe point, after the drain latch is armed and
// before the next quote; every field is read per quote by the maker, so no order-path structure changes.
struct StrategyHotConfig
{
    double target_notional_usd{0.0};
    double usd_cap_k{0.0};
    double refresh_price_bps{0.0};
    uint64_t refresh_price_ticks{2};
    double as_skew_bps{0.0};
    int64_t skew_limit{0};
    bool linear_skew_off{false};
    bool as_skew_steady{false};
    double as_skew_vol_scale_ref_bps{0.0};
    bool as_skew_inward_round{false};
    double max_exposure_usd{0.0};
};

class Strategy
{
   public:
    // Phase 5a: the regime the session resolved for this minute from the seat's `schedule` table. The default keeps a
    // strategy that does not quote (a carry or a trend follower) unchanged; the maker family overrides it.
    virtual void set_regime(RegimeMode mode, uint64_t order_size, uint64_t inventory_limit, double spread_ticks,
                            double skew_bps)
    {
        (void)mode;
        (void)order_size;
        (void)inventory_limit;
        (void)spread_ticks;
        (void)skew_bps;
    }

    // The session hands the reduce-only kill mode down when its loss latch trips (the mode is cleared when the latch
    // expires); a strategy that cannot shed a position leaves it as the no-op it is.
    virtual void set_kill_mode(KillMode mode) { (void)mode; }

    // The per-view never-flip contract (Phase 1, owner 2026-12-30): true while the strategy must quote only the
    // reducing side -- ReduceOnly/WindDown, the kill latch, or the carried position above L_max/max_exposure. The
    // pipeline turns this into its own exits_only latch, so an adding order cannot leave even if a strategy path
    // forgets the regime clamp. A strategy that cannot reduce leaves it false.
    virtual bool exits_only_required() const { return false; }

    // The account exposure ceiling from --max-exposure-usd (0 = not named): the strategy reads it to raise the same
    // per-view never-flip flag when a price move carries |q|*P*ctVal above the ceiling. A strategy without a position
    // leaves it as the no-op it is.
    virtual void set_max_exposure_usd(double limit) { (void)limit; }

    // Phase 2 (lane B): the SIGHUP hot reload. A strategy that can quote under a swapped config overrides these; the
    // reload handler refuses a v2 sidecar on a strategy that cannot (`supports_hot_config`), so a default no-op can
    // never leave the engine believing a resize took effect. The drain latch is armed before the caps swap and the
    // strategy's own `exits_only_required()` carries it to the pipeline's never-flip gate.
    virtual bool supports_hot_config() const { return false; }
    virtual void set_hot_config(const StrategyHotConfig& config) { (void)config; }
    virtual void set_drain(bool on) { (void)on; }
    virtual bool drain_latched() const { return false; }
    virtual bool over_cap() const { return false; }
    virtual bool over_exposure() const { return false; }
    // Cancel the resting quotes and rebuild them under the new config at the next view (`force_full_refresh_`).
    virtual void request_hot_requote() {}

    // The engine's shadow state, for the default-off I1/I2/I3 policy only: the strategy reads sigma_short (I1), rv15
    // (I3) and the displayed queue at a candidate quote (diagnostic). It is null when no policy flag is on and when
    // the session has no shadow state; a strategy that does not read it leaves this as the no-op it is.
    virtual void set_shadow_state(const ShadowState* shadow) { (void)shadow; }

    // The engine's fair value at the last view (the regime transition's basis line marks the position against it);
    // 0.0 for a strategy that carries no fair price.
    virtual double fair_price() const { return 0.0; }

    // The effective A-S skew the strategy is quoting with (the regime may have set it from the schedule row): the
    // runtime state reads this rather than the row, so a zero row no longer masks the flag.
    virtual double as_skew_bps() const { return 0.0; }

    // The strategy's own flow-volatility estimate (ticks/second): the A-S scaling reads it; a strategy without one
    // leaves it at zero and the scaling off.
    virtual double flow_volatility_ticks() const { return 0.0; }

    // Phase 5a: a regime transition into STANDBY (or out of it into ACTIVE) resets the market-view state machine, so
    // the next ACTIVE window starts as a fresh process would -- the equality the old window mode defines. The
    // position, the account and the order bookkeeping are NOT part of the view state and must survive.
    virtual void reset_view_state() {}

    // Phase 5a: the STANDBY boundary's close-out flattens the residual through the pipeline (the live window's
    // graceful stop), whose fills the strategy did not submit; this hands the resulting account position back to the
    // strategy so the next ACTIVE window quotes against the real one. A flat position clears the carried entry.
    virtual void sync_position(int64_t position) { (void)position; }

    // Phase 3 (stateless Exchange-SSOT start): a position adopted from the venue at start. Unlike `sync_position` --
    // which only hands back a quantity after a fill or close-out -- this seeds the carried entry's basis: the adoption
    // mark is the average entry and the episode mid, and the open moment is `ts` (the adoption's wall clock), so
    // aging, hold and wind-down read a fresh full window from adoption rather than zero. `entry_fees` is not the
    // strategy's: the ledger carries it (0 on adoption). A strategy with no carried-position state calls
    // `sync_position` and leaves the rest as no-op.
    virtual void adopt_position(int64_t position, double average_price, uint64_t ts)
    {
        (void)average_price;
        (void)ts;
        sync_position(position);
    }

   public:
    virtual ~Strategy() = default;

    // Called on a top-of-book update; returns orders to submit.
    virtual std::vector<StrategyOrder> on_top_of_book(const std::string& symbol,
                                                      const TopOfBook& tob) = 0;

    virtual std::vector<StrategyOrder> on_l2_market_view(const L2MarketView& view)
    {
        return on_top_of_book(view.symbol.str(), view.top);
    }

    // Called for venue trades before the next strategy decision.
    virtual void on_market_trade(const MarketTrade& trade)
    {
        (void)trade;
    }

    virtual void on_queue_activity(Side side, uint64_t consumed_quantity)
    {
        (void)side;
        (void)consumed_quantity;
    }

    // Called with the latest BBO when the coordinator has one for this symbol.
    virtual void on_market_trade(const MarketTrade& trade, const BboQuote* latest_bbo)
    {
        (void)latest_bbo;
        on_market_trade(trade);
    }

    // Called after an order receives its final ID and before it is sent to the engine.
    virtual void on_order_submitted(const StrategyOrder& order) = 0;

    // Called when a pre-trade control refused an order before the engine saw it. The default does nothing,
    // which keeps every strategy that has no retry policy on the path it was on; a strategy that can wait is
    // told why, so a refusal does not become a retry on every view. The pipeline counts the refusal itself.
    virtual void on_order_rejected(const StrategyOrder& order, std::string_view reason)
    {
        (void)order;
        (void)reason;
    }

    // Returns working orders that must be cancelled before the next quote cycle.
    virtual std::vector<uint64_t> cancel_requests() = 0;

    // An order the strategy would move in place rather than pull and place again. A venue that can amend takes one
    // round trip where the pair takes two and leaves the level empty in between; a venue that cannot, and this replay's
    // engine today, receives the cancel the request would have been, so a strategy may ask unconditionally.
    struct AmendRequest
    {
        uint64_t order_id{0};
        double price{0.0};
        uint64_t quantity{0};
    };
    virtual std::vector<AmendRequest> amend_requests() { return {}; }

    virtual int64_t net_position() const = 0;
    virtual size_t working_order_count() const = 0;

    virtual StrategyMetrics metrics() const
    {
        return {};
    }

    // Called for trade, cancellation, resting, and fill reports.
    virtual void on_order_update(const ExecutionReport& rpt) = 0;

    // The running adverse-selection estimate, pushed by the pipeline as prints resolve. A strategy cannot
    // measure this itself: it never sees the midpoint after a fill, which is exactly what the number is. The
    // default returns nothing, so a strategy that does not ask for it pays nothing.
    // The calibration oracle is attached after construction; the default no-op keeps every other strategy untouched.
    virtual void set_calib_oracle(const toyquant::calib::CalibOracle* oracle) { (void)oracle; }
    virtual uint64_t calib_decisions() const { return 0; }
    virtual std::optional<double> calib_last_probability() const { return std::nullopt; }

    virtual void on_markout_estimate(const MarkoutEstimate& estimate)
    {
        (void)estimate;
    }

    // Sides refused because the adverse-selection gate could not be covered, for a run that asked for it.
    // Reported by the pipeline in its [GATE] line rather than in StrategyMetrics, because a run that does
    // not ask for the gate must produce exactly the output it produced before the gate existed.
    virtual uint64_t markout_gate_skips() const
    {
        return 0;
    }

    // What the heartbeat needs to tell a live quote from a stalled one, without a second copy of the maker's
    // lifecycle. `risk_paused` is the strategy's own halt (the live maker's volatility halt or jump cooldown);
    // `pending_cancel_orders` is how many working orders it asked to pull and is still waiting to end. A resting
    // quote with no cancel outstanding is not a pause -- it is the quote -- so the count, not the working-order
    // count, is the fact that a freeze shows up in. Defaults say "no halt, nothing pending", which is every
    // strategy that does not manage a quote lifecycle.
    struct QuoteState
    {
        bool risk_paused{false};
        std::size_t pending_cancel_orders{0};
    };

    virtual QuoteState quote_state() const
    {
        return {};
    }

    // Orders sent to reduce a position that had grown past the band the run configured, and the quantity they
    // carried. Also reported in the [GATE] line, for the same reason.
    virtual uint64_t flatten_orders() const
    {
        return 0;
    }

    virtual uint64_t flatten_quantity() const
    {
        return 0;
    }

    // Views the max-spread ceiling refused, so the flag's activity is attributable rather than inferred from submissions.
    virtual uint64_t max_spread_skips() const
    {
        return 0;
    }
};
