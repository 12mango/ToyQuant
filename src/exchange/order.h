#pragma once
#include <cstdint>
#include <string>

#include "common/types.h"

namespace exchange {

enum class Side { Buy, Sell };
enum class OrderType { Limit, Market };

struct Order {
    uint64_t id;
    std::string symbol;
    Side side;
    OrderType type;
    double price;
    uint64_t qty;
    uint64_t remaining;
    uint64_t ts;
    std::string owner;
    // Kept last so every aggregate initializer written before this field still compiles and gets the
    // good-till-cancelled default that the engine has always implemented.
    TimeInForce time_in_force{TimeInForce::Gtc};
    // Add-liquidity-only. A venue that honours it refuses to trade an order on arrival and cancels it instead,
    // which is the difference between paying the maker rate and paying the taker rate for the same quote: the
    // quote was priced against a market that had already moved through it. Off by default, so every recorded run
    // keeps the behaviour it had.
    bool post_only{false};
    // A reduce-only order: the venue closes at most the position it holds, so an exit sized up to the contract grid
    // cannot flip the book. The live end-of-session close and the flatten band set it; `OrderLedger::to_exchange_order`
    // turns it into a market order for the in-process matcher, whose fill then has no price of its own to be stopped by
    // (the conservative taker walk), and the pipeline does not let a run-level `--post-only` cancel it.
    bool reduce_only{false};
    // Which quote layer (1 primary, 2..N extra layers), carried through the fill so the attribution can read the
    // paying rung apart from the added ones. Kept last with a default so every aggregate initializer written before
    // this field still compiles.
    uint64_t clip{1};
};

}  // namespace exchange
