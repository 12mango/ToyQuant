#pragma once

#include <cstddef>
#include <cstdint>
#include <cmath>
#include <mutex>
#include <string>
#include <vector>

#include "common/types.h"
#include "common/market_event.h"
#include "orderbook/l2_market_view.h"
#include "orderbook/top_of_book.h"
#include "orderbook/tick_ladder.h"

class L2OrderBook
{
   public:
    explicit L2OrderBook(double tick_size = PRICE_TICK_SIZE)
                : tick_size_(tick_size),
                    price_scale_(1.0 / tick_size)
    {
    }

    void apply_snapshot(const MarketDepthSnapshot& snapshot);
    void apply_incremental_batch(const IncrementalBookBatch& batch);
    TopOfBook top_of_book() const;
    L2MarketView market_view(std::size_t levels = 5, uint64_t gate_ms = 0, bool gate_binary = false) const;
    DepthLevel level(Side side, std::size_t index) const;
    std::size_t depth(Side side) const;
    uint64_t sequence() const;
    // How many incremental batches left the best bid at or above the best ask. `top_of_book()` already reports such
    // a book as nothing and every consumer skips the view, which is the right degradation and an invisible one: a
    // run that ignored four thousand crossed snapshots read exactly like a run whose strategy chose not to quote.
    // A snapshot that arrives crossed is a hard error a few lines up; a stream of diffs can legitimately cross for
    // one batch, so this path counts instead of throwing.
    uint64_t crossed_batches() const;
    const std::string& symbol() const
    {
        return symbol_.str();
    }

   private:
    double price_from_tick(PriceTick tick) const
    {
        const double price = to_price(tick, tick_size_);
        return price_scale_ > 0.0 ? std::round(price * price_scale_) / price_scale_ : price;
    }

    mutable std::mutex mutex_;
    // The name as an interned handle: the book carries it once and every view copies sixteen bytes instead of the name.
    // The first snapshot or batch interns it, and a symbol that changed mid-run is still refused below.
    SymbolName symbol_;
    double tick_size_;
    double price_scale_;
    // Bids run from the highest tick down, asks from the lowest tick up. Both grow their range on
    // demand, so no price window is configured up front.
    TickLadder bids_{true};
    TickLadder asks_{false};
    uint64_t timestamp_{};
    uint64_t local_timestamp_{};
    uint64_t sequence_{};
    bool snapshot_batch_active_{false};
    uint64_t crossed_batches_{};
};