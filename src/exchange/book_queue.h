#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "common/market_event.h"
#include "common/types.h"
#include "exchange/matching_engine.h"

/*
-------------------------------------------
 BookQueueState
-------------------------------------------

The book-side queue state behind the order record's log-only queue columns (`--log-book-queue`). It is fed the
pipeline's own L2 views and market trades, and read by `OrderRecorder` when it writes a submission, a report or a
cancel. Every size here is in the engine's raw units -- the same units as the order's `qty` and the row's
`queue_ahead`, one contract being contract_size x quantity_scale (1e7 on UP/DNA/NES, 1e8 on OL); nothing is
converted to contracts. Nothing in the strategy, the matcher or the accounting reads it: the columns are a measurement of the queue
the engine's own L2 view shows, written beside the record, and they are off unless `--log-book-queue` names them.

What it can and cannot say is bounded by the feed. The L2 view is a top-ten ladder with no order ids, so the
displayed size at a price includes our own resting orders and every order behind us; a queue ahead derived from it
is therefore an upper bound on the external size in front of our order. In a replay the recorded ladder is the
recorded session's book and carries none of this run's synthetic orders, so subtracting our tracked size from it is
right for the live feed and understates `queue_ahead_book` (and overstates the share) in a replay. `OrderRecorder` subtracts the size of
our own resting orders at that price (which it tracks from the submissions and reports it writes) and reports the
remainder as `queue_ahead_book`; the displayed level itself is `level_depth_book`, and `queue_share_book` is our
share of the level, `own / (own + queue_ahead_book)` (a ratio, not a size). `sweep_book` is the public volume that hit our side at our
price since the order was submitted, in the same engine units (a sell print hits bids, a buy print hits asks); an unknown aggressor side is
counted on both sides so a sweep is not under-counted. A price outside the ten-level view has no visible level and
reads as zero, which is honest about what the view showed and not a claim that the exchange's book was empty.
*/
class BookQueueState
{
   public:
    // One L2 view: the displayed ladder, best first, as the engine's own book view carries it. A level with a
    // non-positive price or size is not liquidity and is dropped, the same rule the engine's ladder applies.
    void on_l2_depth(const std::string& symbol, const ExternalLevel* bids, std::size_t bid_count,
                     const ExternalLevel* asks, std::size_t ask_count);
    // The L1 view: only the touch is known, so only the touch level is recorded.
    void on_bbo(const BboQuote& quote);
    // One public print. The side that consumed the queue is the passive side: a sell print hit the bids, a buy
    // print lifted the asks. An unknown aggressor is counted against both sides.
    void on_trade(const MarketTrade& trade);

    // True once a two-sided L2 view (or a BBO) for the symbol has been seen. Rows written before any view leave
    // the book-side fields empty rather than inventing a zero depth.
    bool has_view(const std::string& symbol) const;

    // The displayed size at `price` on `side` in the latest view. Returns false when the symbol has no view at
    // all; returns true with quantity 0 when the view shows no level at that price (which includes a price past
    // the ten visible levels).
    bool displayed(const std::string& symbol, Side side, double price, uint64_t& quantity) const;

    // Cumulative public volume that consumed `side` at `price` since the process started, in engine units. The
    // difference between this at a row and its value when the order was submitted is the order's `sweep_book`.
    uint64_t trade_counter(const std::string& symbol, Side side, double price) const;

    // The volume at that price and own side whose trade timestamp is `ts_ms`, when that is the latest trade
    // millisecond seen at the key; zero otherwise. `OrderRecorder` uses it so a fill row's sweep includes the
    // fill's own print even when the venue's trade feed has not delivered it yet, without counting it twice when
    // it has.
    uint64_t same_ms_volume(const std::string& symbol, Side side, double price, uint64_t ts_ms) const;

   private:
    // Prices are compared in nanounits (1e-9), which is finer than any tick this tree quotes and makes a ladder
    // price and an order price that differ only in floating-point spelling the same level.
    static int64_t price_key(double price);
    struct Level
    {
        int64_t price{0};
        uint64_t quantity{0};
    };
    struct Book
    {
        std::vector<Level> bids;
        std::vector<Level> asks;
        bool seen{false};
    };
    struct TradeKey
    {
        std::string symbol;
        Side side{Side::Unknown};
        int64_t price{0};
        bool operator==(const TradeKey& other) const
        {
            return side == other.side && price == other.price && symbol == other.symbol;
        }
    };
    struct TradeKeyHash
    {
        std::size_t operator()(const TradeKey& key) const
        {
            std::size_t hash = std::hash<std::string>{}(key.symbol);
            hash ^= std::hash<int>{}(static_cast<int>(key.side)) + 0x9e3779b9u + (hash << 6) + (hash >> 2);
            hash ^= std::hash<int64_t>{}(key.price) + 0x9e3779b9u + (hash << 6) + (hash >> 2);
            return hash;
        }
    };
    struct TradeCounter
    {
        uint64_t cumulative{0};
        uint64_t last_ts{0};
        uint64_t volume_at_last_ts{0};
    };

    void count_trade(const std::string& symbol, Side own_side, int64_t price, uint64_t quantity, uint64_t ts);
    const TradeCounter* find_counter(const std::string& symbol, Side side, double price) const;

    std::unordered_map<std::string, Book> books_;
    std::unordered_map<TradeKey, TradeCounter, TradeKeyHash> trades_;
};
