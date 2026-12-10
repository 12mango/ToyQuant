#pragma once

#include <cstdint>

#include "common/symbol.h"
#include "orderbook/top_of_book.h"

struct L2MarketView
{
    // An interned handle rather than a `std::string`: the book sets it once and the pipeline reads it on every event,
    // so what travels is sixteen bytes instead of a copy of the name.
    SymbolName symbol;
    uint64_t ts{0};
    uint64_t local_ts{0};
    TopOfBook top;
    double micro_price{0.0};
    double depth_imbalance{0.0};
    uint64_t bid_depth{0};
    uint64_t ask_depth{0};
    // The top-five sums, beside the configured-depth sums: the depth-depletion state machine's ruler (the v2 #4) is
    // the first five levels, while the strategy's configured depth (200-400 on the live books) is the liquidity view.
    uint64_t bid_top5_depth{0};
    uint64_t ask_top5_depth{0};
    // The same two sums with each level weighted by its age (`L2OrderBook::market_view`'s wall-gate arguments). The
    // imbalance over them is what the wall-persistence gate hands the strategy; 0/0 leaves the credible imbalance at
    // zero, which the strategy reads as "no depth", i.e. the mid.
    double bid_depth_credible{0.0};
    double ask_depth_credible{0.0};
    double depth_imbalance_credible{0.0};
    // The same credible depths over the RAW depth sum: a gate that discounts a level can only damp this imbalance
    // toward zero, never flip or overshoot it (the registered "damp-only" gate shape).
    double depth_imbalance_credible_raw{0.0};
};
