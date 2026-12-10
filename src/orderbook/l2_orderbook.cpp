#include "orderbook/l2_orderbook.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>

void L2OrderBook::apply_snapshot(const MarketDepthSnapshot& snapshot)
{
    if (snapshot.symbol.empty()) throw std::invalid_argument("L2 symbol cannot be empty");
    if (snapshot.ts == 0 || snapshot.sequence == 0)
        throw std::invalid_argument("L2 snapshot timestamp and sequence must be positive");

    std::lock_guard<std::mutex> lock(mutex_);
    if (!symbol_.empty() && snapshot.symbol != symbol_.str())
        throw std::invalid_argument("L2 snapshot symbol changed");
    if (sequence_ != 0 && snapshot.sequence <= sequence_)
        throw std::invalid_argument("L2 snapshot sequence is not increasing");
    if (timestamp_ != 0 && snapshot.ts < timestamp_)
        throw std::invalid_argument("L2 snapshot timestamp moved backwards");

    // Built aside and swapped in, so a snapshot that fails validation leaves the live book as it
    // was. Each ladder sizes its range around the levels it is given.
    TickLadder next_bids(true);
    TickLadder next_asks(false);
    PriceTick previous = 0;
    bool have_previous = false;
    for (const auto& level : snapshot.bids)
    {
        if (!std::isfinite(level.price) || level.price <= 0.0 || level.quantity == 0)
            throw std::invalid_argument("invalid L2 bid level");
        const PriceTick price = to_price_tick(level.price, tick_size_);
        if (price <= 0 || (have_previous && price >= previous))
            throw std::invalid_argument("L2 bids must be strictly descending");
        next_bids.set(price, level.quantity, snapshot.ts);
        previous = price;
        have_previous = true;
    }
    previous = 0;
    have_previous = false;
    for (const auto& level : snapshot.asks)
    {
        if (!std::isfinite(level.price) || level.price <= 0.0 || level.quantity == 0)
            throw std::invalid_argument("invalid L2 ask level");
        const PriceTick price = to_price_tick(level.price, tick_size_);
        if (price <= 0 || (have_previous && price <= previous))
            throw std::invalid_argument("L2 asks must be strictly ascending");
        next_asks.set(price, level.quantity, snapshot.ts);
        previous = price;
        have_previous = true;
    }
    // A snapshot rewrite must not make the whole book young: the unchanged levels keep the age they had.
    next_bids.carry_ages_from(bids_, snapshot.ts);
    next_asks.carry_ages_from(asks_, snapshot.ts);
    if (next_bids.empty() || next_asks.empty())
        throw std::invalid_argument("L2 snapshot must contain both sides");
    if (next_bids.best() > next_asks.best())
        throw std::invalid_argument("L2 snapshot is crossed");

    symbol_ = snapshot.symbol;
    bids_ = std::move(next_bids);
    asks_ = std::move(next_asks);
    timestamp_ = snapshot.ts;
    local_timestamp_ = 0;
    sequence_ = snapshot.sequence;
}

void L2OrderBook::apply_incremental_batch(const IncrementalBookBatch& batch)
{
    if (batch.updates.empty()) return;
    if (batch.symbol.empty() || batch.exchange_ts == 0 || batch.local_ts == 0)
        throw std::invalid_argument("invalid incremental L2 batch metadata");

    std::lock_guard<std::mutex> lock(mutex_);
    if (symbol_.empty()) symbol_ = batch.symbol;
    if (batch.symbol != symbol_.str()) throw std::invalid_argument("L2 incremental symbol changed");
    if (timestamp_ != 0 && batch.exchange_ts < timestamp_)
        throw std::invalid_argument("L2 incremental timestamp moved backwards");
    if (local_timestamp_ != 0 && batch.local_ts < local_timestamp_)
        throw std::invalid_argument("L2 incremental local timestamp moved backwards");

    // A snapshot batch replaces the book, and "one snapshot" is every batch carrying the same exchange timestamp: a
    // venue sends one message per snapshot and the validator makes one batch of its rows, so a second batch with the
    // same ts is the same snapshot delivered in pieces, where re-applying the rows is idempotent. A snapshot that arrives
    // at a *new* timestamp supersedes the book and must clear it. Measured 2026-11-25: OKX's `bbo-tbt` channel sends one
    // such message per top-of-book change, so there every batch is a snapshot -- clearing only on the first transition
    // left the superseded ask standing, the book was crossed in 84 of 94 batches, and the strategy never saw a quotable
    // market while the feed itself was intact.
    const bool reset = batch.has_snapshot();
    if (reset && (!snapshot_batch_active_ || batch.exchange_ts != timestamp_))
    {
        bids_.clear();
        asks_.clear();
    }
    snapshot_batch_active_ = reset;

    for (const auto& update : batch.updates)
    {
        // One message per way a row can be wrong, rather than one for all four. The previous wording named none of
        // them, so a 200 MB depth file with a single broken row reported "invalid L2 incremental update" and left
        // the reader with no way to find it.
        if (update.exchange_ts == 0)
            throw std::invalid_argument("L2 incremental update has no exchange timestamp");
        if (update.local_ts != batch.local_ts)
            throw std::invalid_argument("L2 incremental update local timestamp disagrees with its batch");
        if (update.side == Side::Unknown)
            throw std::invalid_argument("L2 incremental update side is neither bid nor ask");
        if (!std::isfinite(update.price))
            throw std::invalid_argument("L2 incremental update price is not a finite number");
        if (update.price <= 0.0)
            throw std::invalid_argument("L2 incremental update price is not positive: " +
                                        std::to_string(update.price));

        const PriceTick price = to_price_tick(update.price, tick_size_);
        if (price <= 0) throw std::invalid_argument("invalid L2 incremental price");
        // A zero amount removes the level, which is what set() does with a zero quantity.
        if (update.side == Side::Buy) bids_.set(price, update.amount, update.exchange_ts);
        else asks_.set(price, update.amount, update.exchange_ts);
    }

    timestamp_ = batch.exchange_ts;
    local_timestamp_ = batch.local_ts;
    sequence_++;
    // Counted after the batch is applied, because the question is what state the book was left in: one sided books
    // cross nothing, and a book whose bid ladder happens to still hold a level above the new best ask is crossed until
    // the complementing update lands.
    if (!bids_.empty() && !asks_.empty() && bids_.best() >= asks_.best()) ++crossed_batches_;
}

TopOfBook L2OrderBook::top_of_book() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const TickLadder::TopLevels bid = bids_.top_levels(1);
    const TickLadder::TopLevels ask = asks_.top_levels(1);
    if (bid.tick == TickLadder::kNoBest || ask.tick == TickLadder::kNoBest || bid.tick >= ask.tick)
        return {};
    return TopOfBook{price_from_tick(bid.tick), bid.quantity, price_from_tick(ask.tick),
                     ask.quantity};
}

L2MarketView L2OrderBook::market_view(std::size_t levels, uint64_t gate_ms, bool gate_binary) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    L2MarketView view{};
    view.symbol = symbol_;
    view.ts = timestamp_;
    view.local_ts = local_timestamp_;

    // One bounded walk per side produces the touch and the depth sum together. The previous shape asked
    // nth() for each level separately, which restarted the walk from the best slot every time.
    const TickLadder::TopLevels bid = bids_.top_levels(levels, timestamp_, gate_ms, gate_binary);
    const TickLadder::TopLevels ask = asks_.top_levels(levels, timestamp_, gate_ms, gate_binary);
    if (bid.tick == TickLadder::kNoBest || ask.tick == TickLadder::kNoBest || bid.tick >= ask.tick)
        return view;

    view.top = TopOfBook{price_from_tick(bid.tick), bid.quantity, price_from_tick(ask.tick),
                         ask.quantity};
    view.bid_depth = bid.depth;
    view.ask_depth = ask.depth;
    // The top-five sums for the v2 depth-depletion detector: two extra bounded five-step walks, and only when the
    // touch is valid. The configured `levels` walk above stays the strategy's own depth view.
    const TickLadder::TopLevels bid5 = bids_.top_levels(5, timestamp_, gate_ms, gate_binary);
    const TickLadder::TopLevels ask5 = asks_.top_levels(5, timestamp_, gate_ms, gate_binary);
    view.bid_top5_depth = bid5.depth;
    view.ask_top5_depth = ask5.depth;
    // The top-ten snapshots for the ML toxicity gate: the same bounded walk, recorded per level; the missing slots
    // repeat the last level's price with size 0 (the study's padding) so the 10-level OFI compares like with like.
    PriceTick snap_ticks[L2MarketView::kSnapshotLevels] = {};
    uint64_t snap_sizes[L2MarketView::kSnapshotLevels] = {};
    for (int side = 0; side < 2; ++side)
    {
        const TickLadder& ladder = side == 0 ? bids_ : asks_;
        auto& levels = side == 0 ? view.bid_levels : view.ask_levels;
        const std::size_t count = ladder.snapshot_levels(L2MarketView::kSnapshotLevels, snap_ticks, snap_sizes);
        for (std::size_t i = 0; i < L2MarketView::kSnapshotLevels; ++i)
        {
            if (i < count)
                levels[i] = DepthLevelSnapshot{price_from_tick(snap_ticks[i]), static_cast<double>(snap_sizes[i])};
            else
                levels[i] = DepthLevelSnapshot{count > 0 ? price_from_tick(snap_ticks[count - 1]) : 0.0, 0.0};
        }
    }
    view.bid_depth_credible = bid.depth_credible;
    view.ask_depth_credible = ask.depth_credible;
    const double credible_total = view.bid_depth_credible + view.ask_depth_credible;
    if (credible_total > 0.0)
        view.depth_imbalance_credible =
            view.bid_depth_credible / credible_total * 2.0 - 1.0;

    const uint64_t total_depth = view.bid_depth + view.ask_depth;
    if (total_depth > 0)
    {
        view.depth_imbalance = static_cast<double>(view.bid_depth) /
                                   static_cast<double>(total_depth) * 2.0 -
                               1.0;
        // The raw-total normalisation of the credible depths: the gate can only damp the imbalance toward zero,
        // never flip or overshoot it (the registered "damp-only" shape, the churn fix's arm).
        view.depth_imbalance_credible_raw =
            (view.bid_depth_credible - view.ask_depth_credible) / static_cast<double>(total_depth);
    }
    const uint64_t top_depth = view.top.bid_size + view.top.ask_size;
    if (top_depth > 0)
        view.micro_price = (view.top.ask_price * static_cast<double>(view.top.bid_size) +
                            view.top.bid_price * static_cast<double>(view.top.ask_size)) /
                           static_cast<double>(top_depth);
    return view;
}

DepthLevel L2OrderBook::level(Side side, std::size_t index) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    PriceTick tick = 0;
    uint64_t quantity = 0;
    if (side == Side::Buy && bids_.nth(index, tick, quantity))
        return DepthLevel{price_from_tick(tick), quantity};
    if (side == Side::Sell && asks_.nth(index, tick, quantity))
        return DepthLevel{price_from_tick(tick), quantity};
    return {};
}

std::size_t L2OrderBook::depth(Side side) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (side == Side::Buy) return bids_.size();
    if (side == Side::Sell) return asks_.size();
    return 0;
}

uint64_t L2OrderBook::sequence() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return sequence_;
}

uint64_t L2OrderBook::crossed_batches() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return crossed_batches_;
}
