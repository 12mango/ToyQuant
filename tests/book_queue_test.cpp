// The book-side queue state behind `--log-book-queue` and the pipeline hook that feeds it. The state's arithmetic
// is pinned on a synthetic ladder and tape (displayed level lookup, own-side trade counters, same-millisecond fallback
// volume, unknown aggressor), and the hook is pinned both ways: a pipeline with a state records what its L2 views and
// trades carried, and a pipeline without one calls nothing.

#include <cassert>
#include <cmath>
#include <cstdint>
#include <fstream>

#include "accounting/portfolio.h"
#include "app/pipeline.h"
#include "exchange/matching_engine.h"
#include "exchange/book_queue.h"
#include "strategy/maker/legacy/baseline_market_makers.h"
#include "support/test_support.h"

namespace
{
ExternalLevel level(double price, uint64_t quantity)
{
    return ExternalLevel{price, quantity};
}

MarketTrade trade(uint64_t ts, double price, uint64_t quantity, Side aggressor)
{
    return MarketTrade{ts, "UP-USDT-SWAP", price, quantity, aggressor, 0, "okx"};
}
}  // namespace

int main()
{
    // No view yet: nothing is known, and the query says so rather than answering zero as if a book had been seen.
    {
        BookQueueState empty;
        uint64_t quantity = 123;
        assert(!empty.has_view("UP-USDT-SWAP"));
        assert(!empty.displayed("UP-USDT-SWAP", Side::Buy, 0.0477, quantity));
        assert(quantity == 0);
        assert(empty.trade_counter("UP-USDT-SWAP", Side::Buy, 0.0477) == 0);
        assert(empty.same_ms_volume("UP-USDT-SWAP", Side::Buy, 0.0477, 1000) == 0);
    }

    // A synthetic ten-level-side ladder. Levels with a non-positive price or size are not liquidity and are dropped;
    // a price outside the ladder is a visible zero (the view shows no level there), and a float spelling a nanounit
    // apart is the same level.
    {
        BookQueueState state;
        const ExternalLevel bids[] = {level(0.0477, 1000), level(0.0476, 500), level(0.0475, 0)};
        const ExternalLevel asks[] = {level(0.0478, 800), level(0.0479, 300), level(0.0, 10)};
        state.on_l2_depth("UP-USDT-SWAP", bids, 3, asks, 3);
        uint64_t quantity = 0;
        assert(state.has_view("UP-USDT-SWAP"));
        assert(state.displayed("UP-USDT-SWAP", Side::Buy, 0.0477, quantity) && quantity == 1000);
        assert(state.displayed("UP-USDT-SWAP", Side::Buy, 0.0476, quantity) && quantity == 500);
        assert(state.displayed("UP-USDT-SWAP", Side::Buy, 0.0475, quantity) && quantity == 0);
        assert(state.displayed("UP-USDT-SWAP", Side::Buy, 0.047700000000000006, quantity) && quantity == 1000);
        assert(state.displayed("UP-USDT-SWAP", Side::Sell, 0.0478, quantity) && quantity == 800);
        assert(state.displayed("UP-USDT-SWAP", Side::Sell, 0.0480, quantity) && quantity == 0);
        assert(!state.displayed("OTHER", Side::Buy, 0.0477, quantity));
        assert(!state.has_view("OTHER"));
    }

    // Public volume is counted against the side it consumed: a sell print hits bids, a buy print lifts asks, an
    // unknown aggressor is counted on both; the counter is cumulative and the same-millisecond query reads only the
    // latest trade millisecond at that price and side, ignoring an out-of-order older print.
    {
        BookQueueState state;
        state.on_trade(trade(1000, 0.0477, 300, Side::Sell));
        state.on_trade(trade(1000, 0.0477, 100, Side::Sell));
        state.on_trade(trade(1000, 0.0477, 200, Side::Buy));
        assert(state.same_ms_volume("UP-USDT-SWAP", Side::Buy, 0.0477, 1000) == 400);
        assert(state.same_ms_volume("UP-USDT-SWAP", Side::Sell, 0.0477, 1000) == 200);
        state.on_trade(trade(1001, 0.0478, 50, Side::Sell));
        state.on_trade(trade(1002, 0.0477, 70, Side::Unknown));
        assert(state.trade_counter("UP-USDT-SWAP", Side::Buy, 0.0477) == 470);
        // The same-millisecond query reads the latest trade millisecond at that price and side, not a sum over all
        // of them: the unknown print at 1002 became the latest for both sides.
        assert(state.same_ms_volume("UP-USDT-SWAP", Side::Buy, 0.0477, 1000) == 0);
        assert(state.same_ms_volume("UP-USDT-SWAP", Side::Buy, 0.0477, 1001) == 0);
        assert(state.same_ms_volume("UP-USDT-SWAP", Side::Buy, 0.0477, 1002) == 70);
        assert(state.trade_counter("UP-USDT-SWAP", Side::Sell, 0.0477) == 270);
        assert(state.same_ms_volume("UP-USDT-SWAP", Side::Sell, 0.0477, 1002) == 70);
        assert(state.trade_counter("UP-USDT-SWAP", Side::Buy, 0.0478) == 50);
        assert(state.trade_counter("OTHER", Side::Buy, 0.0477) == 0);
        // An out-of-order older print still counts toward the cumulative sweep, and does not become the latest ms.
        state.on_trade(trade(999, 0.0477, 40, Side::Sell));
        assert(state.trade_counter("UP-USDT-SWAP", Side::Buy, 0.0477) == 510);
        assert(state.same_ms_volume("UP-USDT-SWAP", Side::Buy, 0.0477, 1002) == 70);
        assert(state.same_ms_volume("UP-USDT-SWAP", Side::Buy, 0.0477, 1000) == 0);
    }

    // The L1 view knows only the touch, and says so: a deeper price has no visible level and reads zero.
    {
        BookQueueState state;
        BboQuote quote{};
        quote.symbol = "UP-USDT-SWAP";
        quote.bid_price = 0.0477;
        quote.bid_quantity = 900;
        quote.ask_price = 0.0478;
        quote.ask_quantity = 700;
        state.on_bbo(quote);
        uint64_t quantity = 0;
        assert(state.has_view("UP-USDT-SWAP"));
        assert(state.displayed("UP-USDT-SWAP", Side::Buy, 0.0477, quantity) && quantity == 900);
        assert(state.displayed("UP-USDT-SWAP", Side::Sell, 0.0478, quantity) && quantity == 700);
        assert(state.displayed("UP-USDT-SWAP", Side::Buy, 0.0476, quantity) && quantity == 0);
    }

    // The pipeline hook: with a state set, the L2 view and the trade reach it; with none, nothing is recorded and the
    // run is the run that had no state at all.
    {
        test_support::TempFile orders_file("book_queue_orders.csv");
        test_support::TempFile trades_file("book_queue_trades.csv");
        std::ofstream orders = orders_file.open();
        std::ofstream trades = trades_file.open();
        NaiveMarketMaker strategy(10, 0.1, 1.0);
        MatchingEngine engine(1.0, FeeSchedule{.maker_rate = 0.0, .taker_rate = 0.0, .quantity_scale = 1000});
        Portfolio portfolio(1000, 1000.0);
        Pipeline pipeline(orders, trades, strategy, engine, portfolio, 1.0);
        BookQueueState state;
        pipeline.set_book_queue(&state);

        L2MarketView view;
        view.symbol = "L2";
        view.ts = 100;
        view.top = TopOfBook{100.0, 1000, 101.0, 800};
        view.bid_levels[0] = DepthLevelSnapshot{100.0, 1000.0};
        view.ask_levels[0] = DepthLevelSnapshot{101.0, 800.0};
        pipeline.process_l2_market_view(view);
        uint64_t quantity = 0;
        assert(state.has_view("L2"));
        assert(state.displayed("L2", Side::Buy, 100.0, quantity) && quantity == 1000);
        pipeline.process_l2_market_trade(MarketTrade{101, "L2", 100.0, 250, Side::Sell, 0, "okx"});
        assert(state.trade_counter("L2", Side::Buy, 100.0) == 250);
        assert(state.same_ms_volume("L2", Side::Buy, 100.0, 101) == 250);

        // The L1 BBO path also reaches the hook, so a BBO-only run is not silently unrecorded.
        pipeline.process_event(BboQuote{.ts = 102, .symbol = "L1", .bid_price = 99.0, .bid_quantity = 700,
                                        .ask_price = 101.0, .ask_quantity = 600, .exchange = "okx"});
        assert(state.has_view("L1"));
        assert(state.displayed("L1", Side::Buy, 99.0, quantity) && quantity == 700);

        // Off: a second pipeline with no observer leaves the state untouched by its own symbols.
        Pipeline unobserved(orders, trades, strategy, engine, portfolio, 1.0);
        L2MarketView other = view;
        other.symbol = "QUIET";
        other.ts = 103;
        unobserved.process_l2_market_view(other);
        unobserved.process_l2_market_trade(MarketTrade{104, "QUIET", 100.0, 10, Side::Sell, 0, "okx"});
        assert(!state.has_view("QUIET"));
        assert(state.trade_counter("QUIET", Side::Buy, 100.0) == 0);
    }
    return 0;
}
