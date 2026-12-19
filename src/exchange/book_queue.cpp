#include "exchange/book_queue.h"

#include <cmath>
#include <utility>

namespace
{
constexpr double kPriceKeyScale = 1e9;
}  // namespace

int64_t BookQueueState::price_key(double price)
{
    return static_cast<std::int64_t>(std::llround(price * kPriceKeyScale));
}

void BookQueueState::on_l2_depth(const std::string& symbol, const ExternalLevel* bids, std::size_t bid_count,
                                 const ExternalLevel* asks, std::size_t ask_count)
{
    Book book;
    book.seen = true;
    book.bids.reserve(bid_count);
    book.asks.reserve(ask_count);
    for (std::size_t i = 0; i < bid_count; ++i)
    {
        if (bids[i].price > 0.0 && bids[i].quantity > 0)
            book.bids.push_back(Level{price_key(bids[i].price), bids[i].quantity});
    }
    for (std::size_t i = 0; i < ask_count; ++i)
    {
        if (asks[i].price > 0.0 && asks[i].quantity > 0)
            book.asks.push_back(Level{price_key(asks[i].price), asks[i].quantity});
    }
    books_[symbol] = std::move(book);
}

void BookQueueState::on_bbo(const BboQuote& quote)
{
    // The L1 path has a touch only. Storing one level per side keeps the stated contract honest: a price away
    // from the touch has no visible level and reads zero, rather than keeping a stale deeper ladder alive.
    Book book;
    book.seen = true;
    if (quote.bid_price > 0.0 && quote.bid_quantity > 0)
        book.bids.push_back(Level{price_key(quote.bid_price), quote.bid_quantity});
    if (quote.ask_price > 0.0 && quote.ask_quantity > 0)
        book.asks.push_back(Level{price_key(quote.ask_price), quote.ask_quantity});
    books_[quote.symbol.str()] = std::move(book);
}

void BookQueueState::count_trade(const std::string& symbol, Side own_side, int64_t price, uint64_t quantity,
                                 uint64_t ts)
{
    if (quantity == 0 || own_side == Side::Unknown) return;
    TradeCounter& counter = trades_[TradeKey{symbol, own_side, price}];
    counter.cumulative += quantity;
    if (ts == counter.last_ts)
    {
        counter.volume_at_last_ts += quantity;
    }
    else if (ts > counter.last_ts)
    {
        counter.last_ts = ts;
        counter.volume_at_last_ts = quantity;
    }
    // An out-of-order older print still counts toward the cumulative sweep; it is not the latest millisecond.
}

void BookQueueState::on_trade(const MarketTrade& trade)
{
    if (trade.price <= 0.0 || trade.quantity == 0) return;
    const int64_t price = price_key(trade.price);
    if (trade.aggressor_side == Side::Sell)
        count_trade(trade.symbol, Side::Buy, price, trade.quantity, trade.ts);
    else if (trade.aggressor_side == Side::Buy)
        count_trade(trade.symbol, Side::Sell, price, trade.quantity, trade.ts);
    else
    {
        count_trade(trade.symbol, Side::Buy, price, trade.quantity, trade.ts);
        count_trade(trade.symbol, Side::Sell, price, trade.quantity, trade.ts);
    }
}

bool BookQueueState::has_view(const std::string& symbol) const
{
    const auto found = books_.find(symbol);
    return found != books_.end() && found->second.seen;
}

bool BookQueueState::displayed(const std::string& symbol, Side side, double price, uint64_t& quantity) const
{
    quantity = 0;
    const auto found = books_.find(symbol);
    if (found == books_.end() || !found->second.seen) return false;
    const int64_t key = price_key(price);
    const std::vector<Level>& levels = side == Side::Buy ? found->second.bids : found->second.asks;
    for (const Level& level : levels)
    {
        if (level.price == key)
        {
            quantity = level.quantity;
            return true;
        }
    }
    return true;
}

const BookQueueState::TradeCounter* BookQueueState::find_counter(const std::string& symbol, Side side,
                                                                 double price) const
{
    const auto found = trades_.find(TradeKey{symbol, side, price_key(price)});
    return found == trades_.end() ? nullptr : &found->second;
}

uint64_t BookQueueState::trade_counter(const std::string& symbol, Side side, double price) const
{
    const TradeCounter* counter = find_counter(symbol, side, price);
    return counter == nullptr ? 0 : counter->cumulative;
}

uint64_t BookQueueState::same_ms_volume(const std::string& symbol, Side side, double price, uint64_t ts_ms) const
{
    const TradeCounter* counter = find_counter(symbol, side, price);
    if (counter == nullptr || counter->last_ts != ts_ms) return 0;
    return counter->volume_at_last_ts;
}
