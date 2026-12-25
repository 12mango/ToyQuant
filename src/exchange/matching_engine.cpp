#include "matching_engine.h"

#include <algorithm>
#include <iostream>

#include "common/clock_units.h"
#include "common/instrument_spec.h"
#include "execution_report.h"
#include "order.h"

using exchange::Order;

void MatchingEngine::report_trade(const exchange::Order& order, double price, uint64_t quantity,
                                  LiquidityRole liquidity_role, uint64_t ts, uint64_t queue_ahead)
{
    const double rate = liquidity_role == LiquidityRole::Maker ? fee_schedule_.maker_rate
                                                               : fee_schedule_.taker_rate;
    // Fees are charged on the USD value of the filled quantity. For a spot style instrument that
    // value is price * quantity. For a contract with a fixed USD face value it is the face value
    // times the number of contracts, so a Deribit perp contract pays a fee on 10 USD rather than
    // on the BTC price. fee_on_fill is the one place that says so, because this engine is not the
    // only caller that has to book a fill and charge for it.
    report(ExecutionReport{.order_id = order.id,
                           .side = order.side,
                           .exec_type = ExecType::Trade,
                           .symbol = order.symbol,
                           .price = price,
                           .quantity = quantity,
                           .ts = ts,
                           .owner = order.owner,
                           .liquidity_role = liquidity_role,
                           .fee = fee_on_fill(rate, fee_schedule_.unit_notional_usd, fee_schedule_.multiplier,
                                              fee_schedule_.fee_per_share, price, quantity,
                                              fee_schedule_.quantity_scale) +
                                  schedule_fee_on_fill(fee_schedule_, price, quantity,
                                                       order.side == exchange::Side::Sell,
                                                       liquidity_role == LiquidityRole::Maker),
                           .clip = order.clip,
                           .queue_ahead = queue_ahead});
}

uint64_t MatchingEngine::queue_ahead_at(const std::string& symbol, const Side side,
                                        const double price) const
{
    const SymbolId id = find_symbol(symbol);
    if (id == kUnknownSymbol) return 0;
    const auto book_it = books_.find(id);
    if (book_it == books_.end()) return 0;
    const PriceTick tick = to_price_tick(price, tick_size_);
    if (side == Side::Buy)
    {
        const auto level = book_it->second.bids.find(tick);
        return level == book_it->second.bids.end() ? 0 : level->second.external_queue_ahead;
    }
    const auto level = book_it->second.asks.find(tick);
    return level == book_it->second.asks.end() ? 0 : level->second.external_queue_ahead;
}

void MatchingEngine::send_order(const exchange::Order& order)
{
    if (order_latency_us_ == 0)
    {
        send_order_now(order);
        return;
    }
    // Held until the clock reaches it. The delivery time is taken from the order's own timestamp, so a
    // replay of a feed at a different rate injects the same latency rather than a different one -- and the
    // latency is converted from the microseconds the flag names into the clock's own unit. Without that
    // conversion `--order-latency-us=100000` added a hundred *seconds* to an OKX order (milliseconds) and
    // ten seconds for the cell's "10 ms" arm; measured 2026-11-29 and fixed in the same change.
    in_flight_orders_.emplace_back(order.ts + clock_units_of_us(order.ts, order_latency_us_), order);
    // Also remembered by id, because a cancel that names this order before it lands is the race the next line
    // of the lifecycle makes common: see `cancel_order`.
    in_flight_ids_.insert(order.id);
}

void MatchingEngine::advance_to(uint64_t ts)
{
    // The clock has to move even when nothing is in flight, or a cancel latency would never expire.
    now_ts_ = std::max(now_ts_, ts);
    if (in_flight_orders_.empty()) return;
    std::stable_sort(in_flight_orders_.begin(), in_flight_orders_.end(),
                     [](const auto& left, const auto& right)
                     { return left.first < right.first; });
    while (!in_flight_orders_.empty() && in_flight_orders_.front().first <= ts)
    {
        const exchange::Order order = in_flight_orders_.front().second;
        in_flight_orders_.erase(in_flight_orders_.begin());
        // Forgotten before the delivery, so that from here on the only question a cancel has to answer is whether
        // the order is in `order_index_`: either it rests there, or it was filled on arrival, or it was refused,
        // and the last two mean there is nothing left to cancel.
        in_flight_ids_.erase(order.id);
        // The landing is the synchronous path, so latency decides when an order exists and nothing
        // about how it behaves once it does.
        send_order_now(order);
    }
}

bool MatchingEngine::deliver_pending_order(uint64_t order_id)
{
    const auto it = std::find_if(in_flight_orders_.begin(), in_flight_orders_.end(),
                                 [order_id](const auto& entry) { return entry.second.id == order_id; });
    if (it == in_flight_orders_.end()) return false;
    const uint64_t arrival = it->first;
    const exchange::Order order = it->second;
    in_flight_orders_.erase(it);
    in_flight_ids_.erase(order.id);
    // The arrival the latency gave the order is still the moment the venue would have received it, and the book it
    // trades against is the last one the tape left: there is no later event to advance the clock to.
    now_ts_ = std::max(now_ts_, arrival);
    send_order_now(order);
    return true;
}

void MatchingEngine::reject_order(const exchange::Order& order, const char* reason)
{
    ++rejected_orders_;
    std::cerr << "[ENGINE_REJECT] order=" << order.id << " symbol=" << order.symbol
              << " qty=" << order.qty << " reason=" << reason << " lot_size=" << lot_size_
              << " min_order_quantity=" << min_order_quantity_ << "\n";
}

void MatchingEngine::send_order_now(const exchange::Order& order)
{
    // A reduce-only order may be sized below the venue's minimum: the caller sends the exact excess it is reducing (a
    // fractional position is what partial fills leave), and a venue rounds the size up to its contract grid and caps the
    // order at the position it holds. The in-process matcher had no such rounding, so a flatten order below one contract
    // was rejected, printed to stderr and re-sent on the next view -- measured 2026-12-12, a deep UP day spent more
    // than 180 s on 380k such rejections. Round it up here for the venue's effect. It cannot flip the position: the only
    // reduce-only callers are the flatten (which only fires while the position is above the band) and the live close.
    exchange::Order adjusted = order;
    if (adjusted.reduce_only && adjusted.qty > 0 && adjusted.qty < min_order_quantity_)
    {
        adjusted.qty = min_order_quantity_;
        adjusted.remaining = min_order_quantity_;
    }
    const exchange::Order& effective = adjusted;
    // Every refusal is counted and printed. A rejection used to be a silent return, so a strategy that
    // believed it had a quote resting had none, the pipeline's reserved quantity was never released, and
    // the instrument's own ordering constraints were not enforced at all because the engine had never been
    // told them.
    if (effective.id == 0 || effective.qty == 0 || effective.remaining == 0 || effective.remaining > effective.qty ||
        order_index_.contains(effective.id))
    {
        reject_order(effective, effective.id == 0 ? "missing id"
                            : order_index_.contains(effective.id) ? "duplicate id"
                                                              : "malformed quantities");
        return;
    }
    if (effective.qty % lot_size_ != 0 || effective.qty < min_order_quantity_)
    {
        reject_order(effective, "below the instrument's lot size or minimum quantity");
        return;
    }

    const SymbolId id = symbol_id(effective.symbol);
    auto& book = books_[id];
    const bool immediate = effective.time_in_force != TimeInForce::Gtc;

    // A post-only order may not trade on arrival. The check is the FOK check: the same external capacity and the
    // same book the matcher is about to use, so a venue that refuses to cross cannot disagree with the venue that
    // fills. It is a cancel rather than a rejection because the order was legal -- it simply arrived at a price the
    // market had already gone through, which is exactly the fill a maker pays the taker fee for.
    if (effective.post_only)
    {
        const uint64_t would_trade = external_available(order, id) + internal_available(book, order);
        if (would_trade > 0)
        {
            report(ExecutionReport{.order_id = effective.id,
                                   .side = effective.side,
                                   .exec_type = ExecType::Cancelled,
                                   .symbol = effective.symbol,
                                   .price = effective.price,
                                   .quantity = effective.remaining,
                                   .ts = effective.ts,
                                   .owner = effective.owner,
                                   .cancel_reason = CancelReason::PostOnly});
            return;
        }
    }

    // FOK has to know the whole quantity is available before it trades anything, because a partial fill
    // followed by a cancel is exactly what fill-or-kill forbids. The check uses the same external capacity
    // and the same book the matcher is about to use; a self-trade stops the count because the matcher will
    // refuse to cross that order.
    if (effective.time_in_force == TimeInForce::Fok)
    {
        const uint64_t available = external_available(order, id) + internal_available(book, order);
        if (available < effective.remaining)
        {
            report(ExecutionReport{.order_id = effective.id,
                                   .side = effective.side,
                                   .exec_type = ExecType::Cancelled,
                                   .symbol = effective.symbol,
                                   .price = effective.price,
                                   .quantity = effective.remaining,
                                   .ts = effective.ts,
                                   .owner = effective.owner,
                                   .cancel_reason = CancelReason::Fok});
            return;
        }
    }

    Order remaining_order = effective;
    match_external_bbo(id, remaining_order);
    if (remaining_order.remaining == 0) return;

    const uint64_t unfilled = match(book, remaining_order, !immediate);
    if (unfilled > 0 && immediate)
    {
        // The remainder of an immediate order never rests, so there is nothing to remove from the book:
        // the terminal report is the only record that it ended. An IOC cancel is expected flow, while a
        // FOK cancel is the all-or-nothing condition failing.
        report(ExecutionReport{.order_id = effective.id,
                               .side = effective.side,
                               .exec_type = ExecType::Cancelled,
                               .symbol = effective.symbol,
                               .price = effective.price,
                               .quantity = unfilled,
                               .ts = effective.ts,
                               .owner = effective.owner,
                               .cancel_reason = effective.time_in_force == TimeInForce::Ioc
                                                    ? CancelReason::Ioc
                                                    : CancelReason::Fok});
    }
}

bool MatchingEngine::external_touch(const exchange::Order& order, SymbolId id,
                                    double& execution_price, uint64_t& displayed_quantity) const
{
    const auto quote_it = external_bbo_.find(id);
    if (quote_it == external_bbo_.end()) return false;
    const BboQuote& quote = quote_it->second;
    // A market order (the live close's type) has no price of its own to be stopped by: it takes the best the external
    // book shows, which is the fill a venue's market order gets. The limit's own comparison stays for priced orders.
    const bool market = order.type == exchange::OrderType::Market;
    if (order.side == exchange::Side::Buy && quote.ask_quantity > 0 &&
        (market || to_price_tick(order.price, tick_size_) >= to_price_tick(quote.ask_price, tick_size_)))
    {
        execution_price = quote.ask_price;
        displayed_quantity = quote.ask_quantity;
        return true;
    }
    if (order.side == exchange::Side::Sell && quote.bid_quantity > 0 &&
        (market || to_price_tick(order.price, tick_size_) <= to_price_tick(quote.bid_price, tick_size_)))
    {
        execution_price = quote.bid_price;
        displayed_quantity = quote.bid_quantity;
        return true;
    }
    return false;
}

uint64_t MatchingEngine::capped_external_quantity(uint64_t displayed_quantity) const
{
    if (participation_limit_ >= 1.0) return displayed_quantity;
    return static_cast<uint64_t>(static_cast<double>(displayed_quantity) * participation_limit_);
}

uint64_t MatchingEngine::external_available(const exchange::Order& order, SymbolId id) const
{
    double execution_price = 0.0;
    uint64_t displayed = 0;
    if (!external_touch(order, id, execution_price, displayed)) return 0;
    return capped_external_quantity(displayed);
}

uint64_t MatchingEngine::internal_available(const MEOrderBook& book, const exchange::Order& order) const
{
    uint64_t available = 0;
    const PriceTick limit = to_price_tick(order.price, tick_size_);
    const auto add_level = [&](const PriceLevel& level)
    {
        for (const auto& resting : level.orders)
        {
            if (is_self_trade(resting, order)) return false;
            available += resting.remaining;
            if (available >= order.remaining) return false;
        }
        return true;
    };

    if (order.side == exchange::Side::Buy)
    {
        for (auto it = book.asks.begin(); it != book.asks.end() && it->first <= limit; ++it)
        {
            if (!add_level(it->second)) break;
        }
    }
    else
    {
        for (auto it = book.bids.begin(); it != book.bids.end() && it->first >= limit; ++it)
        {
            if (!add_level(it->second)) break;
        }
    }
    return std::min(available, order.remaining);
}

// The symbol reaches the engine as a string once per entry point and is resolved to an id there, so
// the body below touches integers only. process_l2_top resolves the same symbol for its own state
// and hands the id over, which is why the body is separate from the public override.
void MatchingEngine::process_bbo_for(SymbolId id, const BboQuote& quote)
{
    const auto previous_quote = external_bbo_.find(id);
    const bool has_previous = previous_quote != external_bbo_.end();
    // One conversion per quoted price, instead of the four that the two comparisons and the queue
    // update below used to do separately.
    const PriceTick bid_tick = to_price_tick(quote.bid_price, tick_size_);
    const PriceTick ask_tick = to_price_tick(quote.ask_price, tick_size_);
    const bool same_bid = has_previous &&
                          to_price_tick(previous_quote->second.bid_price, tick_size_) == bid_tick;
    const bool same_ask = has_previous &&
                          to_price_tick(previous_quote->second.ask_price, tick_size_) == ask_tick;
    const uint64_t bid_reduction = same_bid &&
                                           previous_quote->second.bid_quantity > quote.bid_quantity
                                       ? previous_quote->second.bid_quantity - quote.bid_quantity
                                       : 0;
    const uint64_t ask_reduction = same_ask &&
                                           previous_quote->second.ask_quantity > quote.ask_quantity
                                       ? previous_quote->second.ask_quantity - quote.ask_quantity
                                       : 0;
    // Read the previous sizes before the store below. Assigning into external_bbo_ can rehash the
    // container, and the queue update further down used to dereference the same iterator again
    // afterwards. That was safe only because a rehash cannot happen once the key exists.
    const uint64_t previous_bid_quantity = has_previous ? previous_quote->second.bid_quantity : 0;
    const uint64_t previous_ask_quantity = has_previous ? previous_quote->second.ask_quantity : 0;
    const bool bid_has_public_trade =
        last_bid_trade_ts_[id] > (has_previous ? previous_quote->second.ts : 0);
    const bool ask_has_public_trade =
        last_ask_trade_ts_[id] > (has_previous ? previous_quote->second.ts : 0);
    external_bbo_[id] = quote;

    if (!queue_ahead_ids_.contains(id)) return;
    const auto book_it = books_.find(id);
    if (book_it == books_.end()) return;
    // The conservative model removes nothing from the queue, so the section below is skipped rather than
    // run twice per update to multiply by zero. `QueueAheadModel` answers the same for that model, so the
    // two agree about it; this is the fast path, not a second definition.
    if (queue_ahead_model_.removes_nothing()) return;

    // The arithmetic behind the four models is in `queue_model.h`. What happens here is the application of
    // it to the level that moved, once per side, and the two counters that say how much of the queue was
    // taken out by a displayed decrease rather than by a public trade.
    const auto apply_quantity_change = [&](Side side, PriceTick price, uint64_t reduction,
                                           uint64_t previous_quantity)
    {
        if (reduction == 0) return;
        uint64_t* queue_ahead = nullptr;
        if (side == Side::Buy)
        {
            const auto level = book_it->second.bids.find(price);
            if (level != book_it->second.bids.end())
                queue_ahead = &level->second.external_queue_ahead;
        }
        else
        {
            const auto level = book_it->second.asks.find(price);
            if (level != book_it->second.asks.end())
                queue_ahead = &level->second.external_queue_ahead;
        }
        if (queue_ahead == nullptr || *queue_ahead == 0) return;
        const uint64_t inferred = std::min(
            *queue_ahead,
            queue_ahead_model_.advance_quantity(reduction, previous_quantity, *queue_ahead));
        *queue_ahead -= inferred;
        if (side == Side::Buy)
            buy_queue_from_quantity_changes_ += inferred;
        else
            sell_queue_from_quantity_changes_ += inferred;
    };
    if (!bid_has_public_trade)
        apply_quantity_change(Side::Buy, bid_tick, bid_reduction, previous_bid_quantity);
    if (!ask_has_public_trade)
        apply_quantity_change(Side::Sell, ask_tick, ask_reduction, previous_ask_quantity);
}

void MatchingEngine::process_bbo(const BboQuote& quote)
{
    ++event_counter_;
    // The clock advances before the event is applied, so an order whose latency expired at this
    // timestamp is in the book by the time this event can trade against it.
    advance_to(quote.ts);
    apply_pending_cancels();
    if (!is_usable_quote(quote))
    {
        // An unusable quote drops the stored one. A symbol the engine has never seen has nothing to
        // drop, so this lookup deliberately does not register it.
        const SymbolId id = find_symbol(quote.symbol);
        if (id != kUnknownSymbol) external_bbo_.erase(id);
        return;
    }
    process_bbo_for(symbol_id(quote.symbol), quote);
}

void MatchingEngine::process_l2_top(const BboQuote& quote)
{
    ++event_counter_;
    advance_to(quote.ts);
    apply_pending_cancels();
    const SymbolId id = symbol_id(quote.symbol);
    queue_ahead_ids_.insert(id);

    // The two quotes below are also the keys this side writes into the book, so the conversions are
    // shared instead of repeated once per lookup.
    const PriceTick bid_tick = to_price_tick(quote.bid_price, tick_size_);
    const PriceTick ask_tick = to_price_tick(quote.ask_price, tick_size_);
    const auto previous = l2_top_bbo_.find(id);
    const bool bid_moved = previous == l2_top_bbo_.end() ||
                           to_price_tick(previous->second.bid_price, tick_size_) != bid_tick;
    const bool ask_moved = previous == l2_top_bbo_.end() ||
                           to_price_tick(previous->second.ask_price, tick_size_) != ask_tick;
    l2_top_bbo_[id] = quote;
    if (is_usable_quote(quote)) process_bbo_for(id, quote);
    else external_bbo_.erase(id);

    auto book_it = books_.find(id);
    if (book_it == books_.end()) return;
    if (bid_moved)
    {
        const auto level = book_it->second.bids.find(bid_tick);
        if (level != book_it->second.bids.end())
            level->second.external_queue_ahead = scale_arrival(quote.bid_quantity);
    }
    if (ask_moved)
    {
        const auto level = book_it->second.asks.find(ask_tick);
        if (level != book_it->second.asks.end())
            level->second.external_queue_ahead = scale_arrival(quote.ask_quantity);
    }
}

void MatchingEngine::process_l2_depth(const BboQuote& quote, const ExternalLevel* bids, std::size_t bid_count,
                                      const ExternalLevel* asks, std::size_t ask_count)
{
    // The ladder is copied, not referenced: the book that built the view lives for one event, while the engine may be
    // asked to fill an order a latency later than the view that armed the quote. Size-zero padding slots are dropped so
    // the walk only ever pays for levels the feed actually showed.
    // A view that carries no ladder (a synthetic view, an L1 caller) leaves no entry: the engine then keeps the
    // touch-only fill, which is what every caller before the model gets and what the unit tests' hand-built views
    // exercise.
    const SymbolId id = symbol_id(quote.symbol);
    ExternalLadder ladder;
    const auto previous_it = external_ladder_.find(id);
    const ExternalLadder* previous = previous_it != external_ladder_.end() ? &previous_it->second : nullptr;
    // The feed's display does not include the fills this simulator book, so a level is replenished only when the feed
    // shows it *larger* than before: an unchanged size keeps the consumed amount (the same liquidity must not be
    // traded twice), and a decrease never creates availability.
    const auto merge_levels = [previous](bool ask_side, const ExternalLevel* levels, std::size_t count,
                                         std::vector<ExternalLadder::Level>& out)
    {
        if (levels == nullptr) return;
        for (std::size_t i = 0; i < count; ++i)
        {
            if (levels[i].quantity == 0) continue;
            ExternalLadder::Level level{.price = levels[i].price, .displayed = levels[i].quantity, .consumed = 0};
            if (previous != nullptr)
            {
                const auto& stored = ask_side ? previous->asks : previous->bids;
                for (const auto& old : stored)
                {
                    if (std::abs(old.price - level.price) < 1e-12)
                    {
                        // The consumption is cumulative and the availability is the feed's display minus it
                        // (`displayed - consumed`). The feed does not know about this run's taker fills, so an unchanged
                        // display must not replenish what was already taken, and a rise in the display is the only new
                        // liquidity -- it shows up as `displayed - consumed` growing. The reset-on-any-increase form
                        // let a busy level that ticked up by one contract release a ten-contract consumption again
                        // (measured 2026-12-12: a deep UP day re-traded the same display on every event).
                        level.consumed = std::min(old.consumed, level.displayed);
                        break;
                    }
                }
            }
            out.push_back(level);
        }
    };
    merge_levels(false, bids, bid_count, ladder.bids);
    merge_levels(true, asks, ask_count, ladder.asks);
    if (ladder.bids.empty() && ladder.asks.empty()) external_ladder_.erase(id);
    else external_ladder_[id] = std::move(ladder);
    // The touch keeps its own bookkeeping (the queue model, the touch BBO), unchanged: the ladder is what the aggressive
    // path adds, not a second definition of the quote.
    process_l2_top(quote);
}

uint64_t MatchingEngine::scale_arrival(uint64_t displayed) const
{
    // 1.0 returns the value untouched, which is what keeps every recorded run byte-identical when the
    // parameter is left alone.
    if (arrival_share_ >= 1.0) return displayed;
    return static_cast<uint64_t>(static_cast<double>(displayed) * arrival_share_ + 0.5);
}

uint64_t MatchingEngine::displayed_quantity_ahead(const Order& order) const
{
    const SymbolId id = find_symbol(order.symbol);
    if (id == kUnknownSymbol || !queue_ahead_ids_.contains(id)) return 0;
    const auto quote_it = external_bbo_.find(id);
    if (quote_it == external_bbo_.end()) return 0;

    const auto& quote = quote_it->second;
    // A resting order is never first in the queue: the side it joins already shows size. The
    // displayed best size of that side is the only estimate a top-of-book feed provides, and it
    // is the minimum honest one.
    //
    // This used to return 0 whenever the order price was not exactly the best price. An order
    // resting behind the touch then had no queue in front of it and filled in full as soon as
    // any trade printed through its level, which is both wrong and selectively optimistic: those
    // are exactly the prints where the market is moving against the resting side.
    if (order.side == exchange::Side::Buy) return scale_arrival(quote.bid_quantity);
    return scale_arrival(quote.ask_quantity);
}

void MatchingEngine::match_external_bbo(SymbolId id, Order& order)
{
    // The ladder is the conservative path: an aggressive order has to pay the depth it consumes, not the touch price for
    // every unit. An engine that was never told a ladder has no entry here and keeps the touch-only fill below, which is
    // what every run before the model had.
    const auto ladder_it = external_ladder_.find(id);
    if (ladder_it != external_ladder_.end())
    {
        const std::vector<ExternalLadder::Level>& levels =
            order.side == exchange::Side::Buy ? ladder_it->second.asks : ladder_it->second.bids;
        // A ladder with nothing on the order's opposite side is no better than no ladder at all: fall through to the
        // touch path rather than refusing the fill.
        if (!levels.empty())
        {
            match_external_ladder(id, order, ladder_it->second);
            return;
        }
    }
    double execution_price = 0.0;
    uint64_t displayed = 0;
    if (!external_touch(order, id, execution_price, displayed)) return;

    const uint64_t traded = std::min(order.remaining, capped_external_quantity(displayed));
    if (traded == 0) return;
    order.remaining -= traded;

    BboQuote& quote = external_bbo_.find(id)->second;
    (order.side == exchange::Side::Buy ? quote.ask_quantity : quote.bid_quantity) -= traded;

    report_trade(order, execution_price, traded, LiquidityRole::Taker, order.ts);
    report(ExecutionReport{
        .order_id = order.id,
        .side = order.side,
        .exec_type = order.remaining == 0 ? ExecType::Filled : ExecType::PartialFill,
        .symbol = order.symbol,
        .price = order.price,
        .quantity = order.remaining,
        .ts = order.ts,
        .owner = order.owner});
}

void MatchingEngine::match_external_ladder(SymbolId id, Order& order, ExternalLadder& ladder)
{
    std::vector<ExternalLadder::Level>& levels = order.side == exchange::Side::Buy ? ladder.asks : ladder.bids;
    const bool market = order.type == exchange::OrderType::Market;
    bool traded_any = false;
    const PriceTick limit = to_price_tick(order.price, tick_size_);
    for (ExternalLadder::Level& level : levels)
    {
        if (order.remaining == 0) break;
        if (level.available() == 0) continue;
        const PriceTick level_tick = to_price_tick(level.price, tick_size_);
        // A limit order stops at its own price; a market order has no price of its own and takes whatever the displayed
        // ladder shows, which is what the venue's market order gets. Both are the taker side and pay the taker fee.
        if (!market && (order.side == exchange::Side::Buy ? level_tick > limit : level_tick < limit)) break;
        // Conservative: one displayed level may give at most the configured share of the size still shown there after
        // this run's own earlier fills, and the model never invents replenishment it did not see. The walk therefore
        // pays a worse price for every level past the first instead of assuming the touch repeats.
        const uint64_t available = capped_external_quantity(level.available());
        const uint64_t traded = std::min(order.remaining, available);
        if (traded == 0) break;
        report_trade(order, level.price, traded, LiquidityRole::Taker, order.ts);
        order.remaining -= traded;
        level.consumed += traded;
        external_taker_quantity_ += traded;
        ++external_taker_fills_;
        traded_any = true;
        consume_displayed(id, order.side, level.price, traded);
    }
    // The order's own status is a second report, as the touch-only path above also sends: a fill report books the trade,
    // and the status report is what lets the submitter learn the order is done. Without it an order that filled entirely
    // against the ladder stayed "working" in every reader's table -- the strategy's flatten gate, which waits for this
    // report, never released (measured 2026-12-12: one flatten order per day and a position that ran to the exposure cap).
    if (traded_any)
        report(ExecutionReport{.order_id = order.id,
                               .side = order.side,
                               .exec_type = order.remaining == 0 ? ExecType::Filled : ExecType::PartialFill,
                               .symbol = order.symbol,
                               .price = order.price,
                               .quantity = order.remaining,
                               .ts = order.ts,
                               .owner = order.owner});
}

void MatchingEngine::consume_displayed(SymbolId id, exchange::Side taker_side, double price, uint64_t quantity)
{
    const auto book_it = books_.find(id);
    if (book_it == books_.end()) return;
    const PriceTick tick = to_price_tick(price, tick_size_);
    // The two sides have different comparators, so they are not a ternary type: the same lookup is written per side.
    if (taker_side == exchange::Side::Buy)
    {
        const auto level = book_it->second.asks.find(tick);
        if (level == book_it->second.asks.end()) return;
        level->second.external_queue_ahead =
            level->second.external_queue_ahead > quantity ? level->second.external_queue_ahead - quantity : 0;
        return;
    }
    const auto level = book_it->second.bids.find(tick);
    if (level == book_it->second.bids.end()) return;
    level->second.external_queue_ahead =
        level->second.external_queue_ahead > quantity ? level->second.external_queue_ahead - quantity : 0;
    // The queue model's wait at this level is part of the same displayed size, so a passive fill later in the event
    // must not trade over liquidity the taker already consumed.
    level->second.external_queue_ahead =
        level->second.external_queue_ahead > quantity ? level->second.external_queue_ahead - quantity : 0;
}

void MatchingEngine::process_market_trade(const MarketTrade& trade)
{
    ++event_counter_;
    advance_to(trade.ts);
    const SymbolId id = symbol_id(trade.symbol);
    if (trade.aggressor_side == Side::Sell)
        last_bid_trade_ts_[id] = std::max(last_bid_trade_ts_[id], trade.ts);
    else if (trade.aggressor_side == Side::Buy)
        last_ask_trade_ts_[id] = std::max(last_ask_trade_ts_[id], trade.ts);
    const auto quote_it = external_bbo_.find(id);
    // Consuming the displayed size here is separate from the queue model. Whenever a public trade
    // prints at the best bid or ask, that much of the displayed size is gone, and a later taker
    // order must not be allowed to fill against liquidity that has already traded.
    //
    // This block used to be gated on queue_ahead_ids_ as well, which only process_l2_top
    // populates. On the L1 path that gate was never satisfied, so the stored best bid and ask
    // quantities never shrank from public trades and taker fills were capped by a stale size.
    if (quote_it != external_bbo_.end())
    {
        auto& quote = quote_it->second;
        if (trade.aggressor_side == Side::Sell &&
            to_price_tick(trade.price, tick_size_) == to_price_tick(quote.bid_price, tick_size_))
            quote.bid_quantity = quote.bid_quantity > trade.quantity
                                     ? quote.bid_quantity - trade.quantity
                                     : 0;
        else if (trade.aggressor_side == Side::Buy &&
                 to_price_tick(trade.price, tick_size_) ==
                     to_price_tick(quote.ask_price, tick_size_))
            quote.ask_quantity = quote.ask_quantity > trade.quantity
                                     ? quote.ask_quantity - trade.quantity
                                     : 0;
    }
    process_market_order(id, trade.symbol, trade.aggressor_side, trade.price, trade.quantity,
                         trade.ts);
    apply_pending_cancels();
}

void MatchingEngine::process_market_order(SymbolId id, const std::string& symbol, Side side,
                                          double price, uint64_t quantity, uint64_t ts)
{
    if (side == Side::Unknown || quantity == 0) return;

    // External market ticks are treated as synthetic market orders from the venue.
    exchange::Order market_order{
        0,
        symbol,
        side == Side::Buy ? exchange::Side::Buy : exchange::Side::Sell,
        exchange::OrderType::Market,
        price,
        quantity,
        quantity,
        ts,
        "Market"};
    auto& book = books_[id];
    (void)match(book, market_order, false);
}

void MatchingEngine::cancel_order(uint64_t order_id)
{
    // Two cases, and the second one is the fix. An order the venue is holding is a cancel's normal target. An order
    // still waiting out its own placement latency is one the venue has not received, so it cannot be cancelled yet
    // and must not be forgotten either: the request is parked and applied when the order lands.
    //
    // It was discarded here, and that is the defect this method now does not have. Measured 2026-11-25 on the OKX
    // maker with the order and the cancel on the same 30 ms link: the baseline configuration submitted 1,275 quotes
    // at zero latency and 31 at 30 ms, and `longest_wait_filled_cycles` went from 684 to 26,570 -- the strategy was
    // waiting for quotes it had already tried to pull, so the collapse read as a property of the configuration
    // rather than as an artefact of the replay.
    const bool working = order_index_.contains(order_id);
    if (!working && !in_flight_ids_.contains(order_id))
    {
        // Nothing this cancel can name: the order filled, was cancelled, or was refused. Dropping the request is the
        // same answer `cancel_order_immediate` gives, and parking it would fire the cancel against a later order
        // that reused the id.
        return;
    }

    // A synchronous engine answers inside the call, which is the shape every recorded run without a latency has.
    if (working && cancel_delay_events_ == 0 && cancel_latency_us_ == 0)
    {
        cancel_order_immediate(order_id);
        return;
    }
    // Both delays are measured from the request rather than from the order's arrival -- `now_ts_` is the market event
    // the strategy decided on and `event_counter_` is the event it decided at -- so a cancel is due when its own link
    // says so, and `apply_pending_cancels` is what makes it wait for the landing if that is later. The latency is the
    // flag's microseconds converted into the clock's unit, the same way the landing is.
    pending_cancels_[order_id] = {event_counter_ + cancel_delay_events_,
                                  now_ts_ + clock_units_of_us(now_ts_, cancel_latency_us_)};
}

void MatchingEngine::apply_pending_cancels()
{
    for (auto it = pending_cancels_.begin(); it != pending_cancels_.end();)
    {
        if (it->second.due_event > event_counter_ || it->second.due_time > now_ts_)
        {
            ++it;
            continue;
        }
        // Arrived, but the order it names has not: a venue cannot cancel what it does not hold, so the entry waits
        // for the landing instead of being spent. This is where a cancel that raced its own placement used to
        // disappear; `advance_to` delivers the landing, so the next event that follows it applies the cancel.
        if (!order_index_.contains(it->first) && in_flight_ids_.contains(it->first))
        {
            ++it;
            continue;
        }
        const uint64_t order_id = it->first;
        it = pending_cancels_.erase(it);
        cancel_order_immediate(order_id);
    }
}

void MatchingEngine::cancel_order_immediate(uint64_t order_id)
{
    auto it = order_index_.find(order_id);
    if (it == order_index_.end()) return;

    Order* ord = it->second;
    const Order cancelled_order = *ord;
    auto& book = books_[symbol_id(cancelled_order.symbol)];

    const auto remove_from = [&](auto& levels)
    {
        auto pit = levels.find(to_price_tick(cancelled_order.price, tick_size_));
        if (pit == levels.end()) return;
        pit->second.orders.remove_if([&](const Order& o) { return o.id == order_id; });
        if (pit->second.orders.empty()) levels.erase(pit);
    };
    if (cancelled_order.side == exchange::Side::Buy)
        remove_from(book.bids);
    else
        remove_from(book.asks);
    order_index_.erase(it);

    report(ExecutionReport{.order_id = order_id,
                           .side = cancelled_order.side,
                           .exec_type = ExecType::Cancelled,
                           .symbol = cancelled_order.symbol,
                           .price = cancelled_order.price,
                           .quantity = cancelled_order.remaining,
                           .ts = cancelled_order.ts,
                           .owner = cancelled_order.owner,
                           .cancel_reason = CancelReason::User});
}

void MatchingEngine::amend_order(uint64_t order_id, double price, uint64_t quantity)
{
    // A venue's amend moves the order it already holds. Three facts make it worth having -- one round trip instead of
    // two, the id unchanged, and no gap at the level while the pair would have been in flight -- and one makes it
    // expensive: the amended order re-queues, so the priority it had at the old price is gone. Modelling both is the
    // point; a replay that kept the queue position would report an amend as free and the venue does not.
    auto it = order_index_.find(order_id);
    if (it == order_index_.end())
    {
        // The venue does not hold the order: a fill or a cancel got there first. The strategy updates its own record when
        // it asks, so the report that follows is what corrects the two; inventing a terminal state here is the error the
        // recovery path exists to avoid.
        return;
    }
    Order& resting = *it->second;
    const uint64_t filled = resting.qty - resting.remaining;
    if (quantity == 0 || quantity <= filled || quantity % lot_size_ != 0 ||
        quantity < min_order_quantity_ || !(price > 0.0))
    {
        reject_order(resting, "amend to a quantity or price the instrument does not accept");
        return;
    }

    // The amended order, and the post-only check the venue applies before it moves anything: an amend into a price that
    // would trade is refused, and the order stays where it was. Refusing before the removal is what makes that true.
    Order amended = resting;
    amended.price = to_price(to_price_tick(price, tick_size_), tick_size_);
    amended.qty = quantity;
    amended.remaining = quantity - filled;
    const SymbolId id = symbol_id(amended.symbol);
    auto& book = books_[id];
    if (amended.post_only)
    {
        const uint64_t would_trade = external_available(amended, id) + internal_available(book, amended);
        if (would_trade > 0)
        {
            reject_order(amended, "post-only amend would trade");
            return;
        }
    }

    // Out of the old level, without a cancel report: the order did not end.
    const auto remove_from = [&](auto& levels)
    {
        auto pit = levels.find(to_price_tick(resting.price, tick_size_));
        if (pit == levels.end()) return;
        pit->second.orders.remove_if([&](const Order& o) { return o.id == order_id; });
        if (pit->second.orders.empty()) levels.erase(pit);
    };
    const exchange::Side side = amended.side;
    const PriceTick new_price = to_price_tick(amended.price, tick_size_);
    // Same price, smaller size: the one amend a venue lets you keep your place for. Removing and re-appending would model
    // it as a re-queue, which prices the size-reduction use -- the one a market maker reaches for when inventory is heavy
    // -- exactly as high as a price move, and there is nothing to move: the order stays where it is, in its place in the
    // level, with a smaller remainder.
    if (new_price == to_price_tick(resting.price, tick_size_) && amended.remaining <= resting.remaining)
    {
        resting.qty = quantity;
        resting.remaining = amended.remaining;
        return;
    }
    order_index_.erase(it);
    if (side == exchange::Side::Buy)
        remove_from(book.bids);
    else
        remove_from(book.asks);

    // Into the new level, at its back -- the same place a fresh placement would land, which is the cost of the amend.
    const auto place_at = [&](auto& levels)
    {
        auto& level = levels[new_price];
        if (level.orders.empty()) level.external_queue_ahead = displayed_quantity_ahead(amended);
        level.orders.push_back(amended);
        order_index_[amended.id] = &level.orders.back();
    };
    if (side == exchange::Side::Buy)
        place_at(book.bids);
    else
        place_at(book.asks);
}

uint64_t MatchingEngine::match(MEOrderBook& book, const Order& incoming, bool rest_incoming)
{
    Order new_order = incoming;  // Copy because matching updates remaining quantity.
    match_side(book, new_order, rest_incoming, incoming.side == exchange::Side::Buy);
    return new_order.remaining;
}

void MatchingEngine::match_side(MEOrderBook& book, Order& new_order, bool rest_incoming,
                                bool buy_side)
{
    uint64_t& qty = new_order.remaining;
    const uint64_t starting_qty = qty;
    const PriceTick incoming_price = to_price_tick(new_order.price, tick_size_);

    // The two books have different comparators, so a generic lambda is what lets one body serve both
    // without turning the whole engine into a template.
    const auto match_levels = [&](auto& levels)
    {
        while (qty > 0 && !levels.empty())
        {
            // Price-time priority:
            // 1) choose the best executable price first
            // 2) within the same price level, match the earliest resting order first
            auto best_it = levels.begin();
            const PriceTick best_price = best_it->first;
            if (buy_side ? incoming_price < best_price : incoming_price > best_price) break;
            // The displayed queue ahead of our resting orders at this level, before the market trade consumed it.
            // Recorded on the maker fill below so the attribution can tell a front-of-queue fill from a back one.
            const uint64_t queue_ahead = best_it->second.external_queue_ahead;

            if (new_order.owner == "Market" && best_it->second.external_queue_ahead > 0)
            {
                const uint64_t consumed = std::min(qty, best_it->second.external_queue_ahead);
                qty -= consumed;
                best_it->second.external_queue_ahead -= consumed;
                queue_ahead_consumed_ += consumed;
                uint64_t& side_consumed =
                    buy_side ? sell_queue_ahead_consumed_ : buy_queue_ahead_consumed_;
                side_consumed += consumed;
                uint64_t& side_cleared =
                    buy_side ? sell_queue_ahead_cleared_ : buy_queue_ahead_cleared_;
                if (best_it->second.external_queue_ahead == 0 &&
                    !best_it->second.orders.empty())
                    ++side_cleared;
                if (qty == 0) break;
            }

            auto& queue = best_it->second.orders;
            while (qty > 0 && !queue.empty())
            {
                Order& resting = queue.front();
                if (is_self_trade(resting, new_order))
                {
                    report(ExecutionReport{.order_id = new_order.id,
                                           .side = new_order.side,
                                           .exec_type = ExecType::Cancelled,
                                           .symbol = new_order.symbol,
                                           .price = new_order.price,
                                           .quantity = qty,
                                           .ts = new_order.ts,
                                           .owner = new_order.owner,
                                           .cancel_reason = CancelReason::SelfTrade});
                    qty = 0;
                    break;
                }
                const uint64_t traded = std::min(qty, resting.remaining);
                report_trade(new_order, to_price(best_price, tick_size_), traded,
                             LiquidityRole::Taker, new_order.ts);
                report_trade(resting, to_price(best_price, tick_size_), traded,
                             LiquidityRole::Maker, new_order.ts, queue_ahead);

                qty -= traded;
                resting.remaining -= traded;
                report(ExecutionReport{
                    .order_id = resting.id,
                    .side = resting.side,
                    .exec_type = resting.remaining == 0 ? ExecType::Filled : ExecType::PartialFill,
                    .symbol = resting.symbol,
                    .price = to_price(best_price, tick_size_),
                    .quantity = resting.remaining,
                    .ts = new_order.ts,
                    .owner = resting.owner});

                if (resting.remaining == 0)
                {
                    order_index_.erase(resting.id);
                    queue.pop_front();
                }
            }
            if (queue.empty()) levels.erase(best_it);
        }
    };

    const auto rest_unfilled = [&](auto& levels)
    {
        auto& level = levels[incoming_price];
        if (level.orders.empty()) level.external_queue_ahead = displayed_quantity_ahead(new_order);
        level.orders.push_back(new_order);
        order_index_[new_order.id] = &level.orders.back();

        report(ExecutionReport{.order_id = new_order.id,
                               .side = new_order.side,
                               .exec_type = ExecType::Resting,
                               .symbol = new_order.symbol,
                               .price = new_order.price,
                               .quantity = qty,
                               .ts = new_order.ts,
                               .owner = new_order.owner});
    };

    if (buy_side)
        match_levels(book.asks);
    else
        match_levels(book.bids);

    if (starting_qty > qty)
    {
        report(ExecutionReport{.order_id = new_order.id,
                               .side = new_order.side,
                               .exec_type = qty == 0 ? ExecType::Filled : ExecType::PartialFill,
                               .symbol = new_order.symbol,
                               .price = new_order.price,
                               .quantity = qty,
                               .ts = new_order.ts,
                               .owner = new_order.owner});
    }

    // Rest any unfilled quantity on our own side of the book.
    if (qty > 0 && rest_incoming)
    {
        if (buy_side)
            rest_unfilled(book.bids);
        else
            rest_unfilled(book.asks);
    }
}
