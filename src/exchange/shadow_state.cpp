#include "exchange/shadow_state.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace
{
constexpr double kPriceKeyScale = 1e9;
constexpr double kEps = 1e-12;

int64_t price_key_of(double price)
{
    return static_cast<std::int64_t>(std::llround(price * kPriceKeyScale));
}

double clamp_nonneg(double v) { return v > 0.0 ? v : 0.0; }

// The tracker's public-trade window and the fit's lambda are both in contracts; the engine carries engine units
// (1 contract = ctVal * quantity_scale = 1e7 on UP/DNA/NES), so every model input goes through contracts_of().
}  // namespace

std::size_t ShadowState::LevelKeyHash::operator()(const LevelKey& key) const
{
    std::size_t hash = std::hash<std::string>{}(key.symbol);
    hash ^= std::hash<int>{}(static_cast<int>(key.side)) + 0x9e3779b9u + (hash << 6) + (hash >> 2);
    hash ^= std::hash<int64_t>{}(key.price) + 0x9e3779b9u + (hash << 6) + (hash >> 2);
    return hash;
}

ShadowState::ShadowState(bool feed_includes_own, double tick_size, double units_per_contract, Allocation allocation)
    : feed_includes_own_(feed_includes_own),
      tick_size_(tick_size > 0.0 ? tick_size : 0.0001),
      units_per_contract_(units_per_contract > 0.0 ? units_per_contract : 1e7),
      allocation_(allocation)
{
}

int64_t ShadowState::price_key(double price) { return price_key_of(price); }

std::string ShadowState::cancel_key(const std::string& symbol, exchange::Side side) const
{
    return symbol + "|" + side_token(side);
}

bool ShadowState::has_view(const std::string& symbol) const
{
    const auto found = books_.find(symbol);
    return found != books_.end() && found->second.seen;
}

double ShadowState::displayed(const Book& book, exchange::Side side, double price) const
{
    const int64_t key = price_key(price);
    const auto& levels = side == exchange::Side::Buy ? book.bids : book.asks;
    for (const auto& level : levels)
    {
        if (price_key(level.first) == key) return static_cast<double>(level.second);
    }
    return 0.0;
}

double ShadowState::own_at_level(const std::string& symbol, exchange::Side side, double price) const
{
    const LevelKey key{symbol, feed_side(side), price_key(price)};
    const auto found = own_level_.find(key);
    return found == own_level_.end() ? 0.0 : found->second;
}

void ShadowState::add_own(const std::string& symbol, exchange::Side side, double price, double delta)
{
    const LevelKey key{symbol, feed_side(side), price_key(price)};
    auto& value = own_level_[key];
    value = clamp_nonneg(value + delta);
    if (value <= 0.0) own_level_.erase(key);
}

double ShadowState::level_flow_5s(const std::string& symbol, exchange::Side side, double price,
                                   uint64_t ts_ms) const
{
    const auto found = level_trades_.find(LevelKey{symbol, feed_side(side), price_key(price)});
    if (found == level_trades_.end()) return 0.0;
    const auto& trades = found->second;
    const uint64_t lo = ts_ms > 5000 ? ts_ms - 5000 : 0;
    double sum = 0.0;
    for (auto it = trades.rbegin(); it != trades.rend(); ++it)
    {
        if (it->first < lo) break;
        if (it->first <= ts_ms) sum += it->second;
    }
    return sum;
}

double ShadowState::tick_bps_for(const std::string& symbol, double mid) const
{
    (void)symbol;
    if (mid <= 0.0) return 0.0;
    return tick_size_ / mid * 1e4;
}

double ShadowState::p_fill(double q, double lambda, double clip, double h_s) const
{
    using namespace shadow_model;
    const double qq = q > 0.0 ? q : 0.0;
    const double ll = lambda > 0.0 ? lambda : 0.0;
    const double cc = clip > 0.0 ? clip : 1.0;
    const double z = kPIntercept + kPLogQ * std::log(qq + 1.0) + kPLogLam * std::log(ll + 1.0) +
                     kPLogClip * std::log(cc);
    const double p5 = 1.0 / (1.0 + std::exp(-z));
    if (std::abs(h_s - 5.0) < 1e-9) return p5;
    return 1.0 - std::pow(1.0 - p5, h_s / 5.0);
}

double ShadowState::as5(double q) const
{
    using namespace shadow_model;
    const double qq = q > 0.0 ? q : 0.0;
    return kAs5A - kAs5B * std::exp(-qq / kAs5Tau);
}

double ShadowState::as_allin(double q, double tick_bps) const
{
    using namespace shadow_model;
    return std::max(as5(q), kAsAllInTicks * tick_bps);
}

double ShadowState::edge_bps_for(const std::string& symbol, exchange::Side side, double price) const
{
    const auto found = l1_.find(symbol);
    if (found == l1_.end() || !found->second.has_mid) return 0.0;
    const double mid = found->second.mid;
    if (mid <= 0.0) return 0.0;
    const double sgn = side == exchange::Side::Buy ? 1.0 : -1.0;
    return sgn * (mid - price) / mid * 1e4;
}

// ---------------------------------------------------------------------------------------------------------
// Read-only accessors for the iteration policy (I1/I2/I3, default off)
// ---------------------------------------------------------------------------------------------------------
bool ShadowState::has_sigma_short(const std::string& symbol) const
{
    return sigma_short_bps(symbol) > 0.0;
}

double ShadowState::sigma_short_bps(const std::string& symbol) const
{
    const auto found = l1_.find(symbol);
    if (found == l1_.end() || found->second.n_returns < shadow_model::kSigmaShortWarmup) return 0.0;
    return std::sqrt(found->second.var_short);
}

double ShadowState::rv15_bps_min(const std::string& symbol) const
{
    const auto found = l1_.find(symbol);
    if (found == l1_.end() || static_cast<int>(found->second.rv_sq.size()) < shadow_model::kRv15WindowS) return 0.0;
    return std::sqrt(found->second.rv_sumsq / static_cast<double>(shadow_model::kRv15WindowS)) * std::sqrt(60.0);
}

double ShadowState::mid_price(const std::string& symbol) const
{
    const auto found = l1_.find(symbol);
    return found != l1_.end() && found->second.has_mid ? found->second.mid : 0.0;
}

double ShadowState::queue_ahead_contracts(const std::string& symbol, Side side, double price) const
{
    const auto found = books_.find(symbol);
    if (found == books_.end() || !found->second.seen || price <= 0.0) return 0.0;
    const exchange::Side feed = side == Side::Buy ? exchange::Side::Buy : exchange::Side::Sell;
    double displayed_units = displayed(found->second, feed, price);
    double own_units = own_at_level(symbol, feed, price);
    if (displayed_units <= 0.0 && own_units <= 0.0 && tick_size_ > 0.0)
    {
        // Nearest-level fallback: a quote rounded to a tick grid can land between the book's displayed levels at
        // that instant; the queue the policy logs is then the nearest level within two ticks (the E[AS] floor makes
        // the diagnostic only, but a blind q=0 would be a wrong diagnostic).
        for (int step = 1; step <= 2 && displayed_units <= 0.0; ++step)
        {
            for (const double shift : {-static_cast<double>(step) * tick_size_, static_cast<double>(step) * tick_size_})
            {
                const double candidate = price + shift;
                if (candidate <= 0.0) continue;
                const double d = displayed(found->second, feed, candidate);
                if (d > 0.0)
                {
                    displayed_units = d;
                    own_units = own_at_level(symbol, feed, candidate);
                    break;
                }
            }
        }
    }
    return clamp_nonneg(displayed_units - own_units) / units_per_contract_;
}

// ---------------------------------------------------------------------------------------------------------
// Feed hooks
// ---------------------------------------------------------------------------------------------------------
void ShadowState::on_l2_depth(const std::string& symbol, const ExternalLevel* bids, std::size_t bid_count,
                              const ExternalLevel* asks, std::size_t ask_count, uint64_t ts_ms)
{
    Book& book = books_[symbol];
    book.seen = true;
    book.bids.clear();
    book.asks.clear();
    for (std::size_t i = 0; i < bid_count; ++i)
    {
        if (bids[i].price > 0.0 && bids[i].quantity > 0)
            book.bids.emplace_back(bids[i].price, bids[i].quantity);
    }
    for (std::size_t i = 0; i < ask_count; ++i)
    {
        if (asks[i].price > 0.0 && asks[i].quantity > 0)
            book.asks.emplace_back(asks[i].price, asks[i].quantity);
    }
    // Top five, best first, for the L1 state; the full ladder stays for the price-level lookup.
    std::sort(book.bids.begin(), book.bids.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });
    std::sort(book.asks.begin(), book.asks.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    if (book.bids.empty() || book.asks.empty()) return;

    L1& l1 = l1_[symbol];
    double bp[5]{}, bq[5]{}, ap[5]{}, aq[5]{};
    for (std::size_t m = 0; m < 5; ++m)
    {
        if (m < book.bids.size())
        {
            bp[m] = book.bids[m].first;
            bq[m] = static_cast<double>(book.bids[m].second);
        }
        else
        {
            bp[m] = book.bids.back().first;
            bq[m] = 0.0;
        }
        if (m < book.asks.size())
        {
            ap[m] = book.asks[m].first;
            aq[m] = static_cast<double>(book.asks[m].second);
        }
        else
        {
            ap[m] = book.asks.back().first;
            aq[m] = 0.0;
        }
    }
    const double mid = (bp[0] + ap[0]) / 2.0;
    const double micro = (bq[0] + aq[0]) > 0.0 ? (bp[0] * aq[0] + ap[0] * bq[0]) / (bq[0] + aq[0]) : mid;
    l1.mid = mid;
    l1.micro = micro;
    l1.has_mid = true;

    if (l1.has_prev)
    {
        double e_sum = 0.0;
        for (std::size_t m = 0; m < 5; ++m)
        {
            const double e = bq[m] * (bp[m] >= l1.bid_px[m] ? 1.0 : 0.0) -
                             l1.bid_sz[m] * (bp[m] <= l1.bid_px[m] ? 1.0 : 0.0) -
                             aq[m] * (ap[m] <= l1.ask_px[m] ? 1.0 : 0.0) +
                             l1.ask_sz[m] * (ap[m] >= l1.ask_px[m] ? 1.0 : 0.0);
            e_sum += e;
        }
        l1.ofi_window.emplace_back(ts_ms, e_sum);
    }
    for (std::size_t m = 0; m < 5; ++m)
    {
        l1.bid_px[m] = bp[m];
        l1.bid_sz[m] = bq[m];
        l1.ask_px[m] = ap[m];
        l1.ask_sz[m] = aq[m];
    }
    l1.has_prev = true;
    while (!l1.ofi_window.empty() && l1.ofi_window.front().first + 250 < ts_ms) l1.ofi_window.pop_front();
    double ofi = 0.0;
    for (const auto& item : l1.ofi_window) ofi += item.second;
    l1.ofi_l5_250 = ofi;

    // Dual-scale sigma on 1 s mid returns: variance EWMA, halflives 30 s (short) and 900 s (long).
    const uint64_t sec = ts_ms / 1000;
    if (!l1.has_boundary_mid)
    {
        l1.boundary_mid = mid;
        l1.last_sec = sec;
        l1.has_boundary_mid = true;
    }
    else if (sec > l1.last_sec && l1.boundary_mid > 0.0 && mid > 0.0)
    {
        const double dt = static_cast<double>(sec - l1.last_sec);
        const double r = std::log(mid / l1.boundary_mid) * 1e4;  // bps
        const double alpha_s = 1.0 - std::pow(0.5, dt / shadow_model::kEwmaShortHalflifeS);
        const double alpha_l = 1.0 - std::pow(0.5, dt / shadow_model::kEwmaLongHalflifeS);
        l1.var_short += alpha_s * (r * r - l1.var_short);
        l1.var_long += alpha_l * (r * r - l1.var_long);
        ++l1.n_returns;
        // I3's rv15: a gap of dt seconds contributes dt one-second slots of r^2/dt, so the window is 900 s of
        // 1 s returns; the ring is evicted oldest-first.
        const int slots = static_cast<int>(std::min<double>(dt, static_cast<double>(shadow_model::kRv15WindowS)));
        const double per_slot = (r * r) / std::max(1.0, dt);
        for (int k = 0; k < slots; ++k)
        {
            l1.rv_sq.push_back(per_slot);
            l1.rv_sumsq += per_slot;
        }
        while (static_cast<int>(l1.rv_sq.size()) > shadow_model::kRv15WindowS)
        {
            l1.rv_sumsq -= l1.rv_sq.front();
            l1.rv_sq.pop_front();
        }
        l1.boundary_mid = mid;
        l1.last_sec = sec;
    }

    // Tracker update for every resting order at this symbol: displayed decreases not explained by trades.
    for (auto& entry : orders_)
    {
        OrderState& order = entry.second;
        if (order.symbol != symbol) continue;
        const double disp = displayed(book, order.side, order.price);
        const double own = own_at_level(symbol, order.side, order.price);
        const double ext = feed_includes_own_ ? clamp_nonneg(disp - own) : clamp_nonneg(disp);
        if (order.has_display)
        {
            const double delta = ext - order.last_ext_disp;
            if (delta < 0.0)
            {
                const double r = -delta;
                const double cancels = clamp_nonneg(r - order.trades_since_book);
                if (cancels > 0.0 && order.last_ext_disp > 0.0 && allocation_ == Allocation::ProRata)
                    order.q_ahead = clamp_nonneg(order.q_ahead - order.q_ahead * cancels / order.last_ext_disp);
            }
            order.trades_since_book = 0.0;
        }
        order.last_ext_disp = ext;
        order.has_display = true;
    }
    last_market_ts_ = std::max(last_market_ts_, ts_ms);
}

void ShadowState::on_bbo(const BboQuote& quote)
{
    ExternalLevel bids[1]{};
    ExternalLevel asks[1]{};
    std::size_t nb = 0;
    std::size_t na = 0;
    if (quote.bid_price > 0.0 && quote.bid_quantity > 0)
        bids[nb++] = ExternalLevel{quote.bid_price, quote.bid_quantity};
    if (quote.ask_price > 0.0 && quote.ask_quantity > 0)
        asks[na++] = ExternalLevel{quote.ask_price, quote.ask_quantity};
    on_l2_depth(quote.symbol.str(), bids, nb, asks, na, quote.ts);
}

void ShadowState::on_trade(const MarketTrade& trade)
{
    const Side passive = trade.aggressor_side == Side::Sell ? Side::Buy
                         : trade.aggressor_side == Side::Buy ? Side::Sell
                                                             : Side::Unknown;
    const double qty = static_cast<double>(trade.quantity);
    if (trade.price > 0.0 && qty > 0.0)
    {
        auto push_side = [&](Side side) {
            if (side == Side::Unknown) return;
            auto& dq = level_trades_[LevelKey{trade.symbol, side, price_key(trade.price)}];
            dq.emplace_back(trade.ts, qty);
            while (!dq.empty() && dq.front().first + 5000 < trade.ts) dq.pop_front();
        };
        push_side(passive);
        if (passive == Side::Unknown)
        {
            push_side(Side::Buy);
            push_side(Side::Sell);
        }
    }
    const int64_t key_price = price_key(trade.price);
    auto& last = level_trade_ms_[LevelKey{trade.symbol, passive, key_price}];
    if (last.first == trade.ts)
        last.second += qty;
    else if (trade.ts >= last.first)
        last = {trade.ts, qty};

    for (auto& entry : orders_)
    {
        OrderState& order = entry.second;
        if (order.symbol != trade.symbol) continue;
        if (price_key(order.price) != key_price) continue;
        const Side order_side = feed_side(order.side);
        if (passive != Side::Unknown && order_side != passive) continue;
        if (qty <= 0.0) continue;
        if (trade.ts != order.last_trade_ts)
        {
            order.q_before_ms = order.q_ahead;
            order.last_trade_ts = trade.ts;
        }
        order.q_ahead = clamp_nonneg(order.q_ahead - qty);
        order.sweep += qty;
        order.trades_since_book += qty;
    }
    last_market_ts_ = std::max(last_market_ts_, trade.ts);
}

// ---------------------------------------------------------------------------------------------------------
// Order lifecycle
// ---------------------------------------------------------------------------------------------------------
ShadowValues ShadowState::base_values(const OrderState& order, uint64_t now_us, double level_depth,
                                      double own_level) const
{
    ShadowValues v;
    v.has_queue = order.has_display;
    v.queue_ahead = clamp_nonneg(order.q_ahead);
    v.queue_share = (own_level + v.queue_ahead) > 0.0 ? own_level / (own_level + v.queue_ahead) : 0.0;
    v.level_depth = level_depth;
    v.sweep = order.sweep;
    v.age_ms = now_us >= order.sub_local_us ? static_cast<double>(now_us - order.sub_local_us) / 1000.0 : 0.0;
    const auto l1 = l1_.find(order.symbol);
    if (l1 != l1_.end() && l1->second.has_mid && l1->second.mid > 0.0)
    {
        const double micro_dev = (l1->second.micro - l1->second.mid) / l1->second.mid * 1e4;
        v.has_fv = true;
        v.fv_bps = micro_dev + shadow_model::kBetaBpsPerContractL5 * l1->second.ofi_l5_250;
        if (l1->second.n_returns >= shadow_model::kSigmaShortWarmup)
        {
            v.has_sigma = true;
            v.sigma_short_bps = std::sqrt(l1->second.var_short);
            const double tb = tick_bps_for(order.symbol, l1->second.mid);
            const double q_ct = contracts_of(v.queue_ahead);
            v.has_delta = true;
            v.delta_bps = shadow_model::kFeeMakerBps + as_allin(q_ct, tb) +
                          shadow_model::kCRisk * v.sigma_short_bps * std::sqrt(shadow_model::kLatencyRiskS);
        }
    }
    return v;
}

ShadowValues ShadowState::ev_values(const OrderState& order, uint64_t now_us) const
{
    const auto bit = books_.find(order.symbol);
    const double disp = (bit != books_.end() && bit->second.seen)
                            ? displayed(bit->second, order.side, order.price)
                            : 0.0;
    const double own = own_at_level(order.symbol, order.side, order.price);
    ShadowValues v = base_values(order, now_us, disp, own);
    if (!order.has_display) return v;
    const auto l1 = l1_.find(order.symbol);
    if (l1 == l1_.end() || !l1->second.has_mid || l1->second.mid <= 0.0) return v;
    const double mid = l1->second.mid;
    const double tb = tick_bps_for(order.symbol, mid);
    const uint64_t now_ms = last_market_ts_;
    const double lambda = contracts_of(level_flow_5s(order.symbol, order.side, order.price, now_ms));
    const double clip = contracts_of(order.qty);
    const double q_ct = contracts_of(order.q_ahead);
    const double edge = edge_bps_for(order.symbol, order.side, order.price);
    const double as_cur = as_allin(q_ct, tb) + shadow_model::kFeeMakerBps;
    const double p_cur = p_fill(q_ct, lambda, clip, shadow_model::kFillHorizonS);
    const double ev_keep = p_cur * (edge - as_cur);
    // Same-price tail: what a fresh order at this price would face; external displayed at the level after
    // removing our own order = displayed - (own - remaining).
    const double own_after = feed_includes_own_ ? clamp_nonneg(own - order.remaining) : 0.0;
    const double q_tail = feed_includes_own_ ? clamp_nonneg(disp - own_after) : clamp_nonneg(disp);
    const double q_tail_ct = contracts_of(q_tail);
    const double as_tail = as_allin(q_tail_ct, tb) + shadow_model::kFeeMakerBps;
    const double p_tail = p_fill(q_tail_ct, lambda, clip, shadow_model::kFillHorizonS);
    const double ev_tail = p_tail * (edge - as_tail);
    // eps = queue value forgone + swap cost; swap cost = fills forgone during the cancel->ack gap (p50 RTT).
    const double qv = std::max(0.0, ev_keep - ev_tail);
    const double p_gap = p_fill(q_ct, lambda, clip, shadow_model::kLatencyDriftS);
    const double c_swap = p_gap * (edge - as_cur);
    const double eps = qv + c_swap;
    v.has_ev = true;
    v.ev_keep_bps = ev_keep;
    v.ev_new_bps = ev_tail;
    v.eps_bps = eps;
    if (ev_keep < 0.0)
        v.decision = "CANCEL";
    else if (ev_tail - ev_keep > eps)
        v.decision = "REPLACE";
    else
        v.decision = "KEEP";
    return v;
}

ShadowValues ShadowState::on_submission(const exchange::Order& order, uint64_t now_us)
{
    OrderState state;
    state.symbol = order.symbol;
    state.side = order.side;
    state.price = order.price;
    state.qty = static_cast<double>(order.qty);
    state.remaining = state.qty;
    state.sub_ts_ms = order.ts;
    state.sub_local_us = now_us;
    const double disp = has_view(order.symbol) ? displayed(books_.at(order.symbol), order.side, order.price) : 0.0;
    const double own_before = own_at_level(order.symbol, order.side, order.price);
    state.q_ahead = feed_includes_own_ ? clamp_nonneg(disp - own_before) : clamp_nonneg(disp);
    state.last_ext_disp = state.q_ahead;
    state.has_display = has_view(order.symbol);

    ShadowValues v = base_values(state, now_us, disp, own_before + state.qty);
    // The re-place comparison: a submission that follows a cancel on the same side within the re-place window
    // logs what the hurdle would have done (KEEP the old order or REPLACE it with this one).
    const auto found = last_cancelled_.find(cancel_key(order.symbol, order.side));
    if (found != last_cancelled_.end() && found->second.valid)
    {
        const LastCancelled& old = found->second;
        const uint64_t now_ms = now_us / 1000;
        if (now_ms >= old.ts_ms && static_cast<double>(now_ms - old.ts_ms) <= shadow_model::kRePlaceWindowMs)
        {
            const auto l1 = l1_.find(order.symbol);
            if (l1 != l1_.end() && l1->second.has_mid && l1->second.mid > 0.0)
            {
                const double mid = l1->second.mid;
                const double tb = tick_bps_for(order.symbol, mid);
                const double lambda = contracts_of(level_flow_5s(order.symbol, order.side, order.price, order.ts));
                const double clip = contracts_of(state.qty);
                const double q_ct = contracts_of(state.q_ahead);
                const double as_new = as_allin(q_ct, tb) + shadow_model::kFeeMakerBps;
                const double p_new = p_fill(q_ct, lambda, clip, shadow_model::kFillHorizonS);
                const double edge_new = edge_bps_for(order.symbol, order.side, order.price);
                const double ev_new = p_new * (edge_new - as_new);
                v.has_ev = true;
                v.ev_keep_bps = old.ev_keep_bps;
                v.ev_new_bps = ev_new;
                v.eps_bps = old.eps_bps;
                // The hurdle's rule is "act if EV_keep < 0 or EV_new - EV_keep > eps": a re-place whose old quote
                // has a negative EV is replaced even when the new quote is not better than the old one, because the
                // hurdle never keeps a negative-EV quote.  KEEP therefore requires the old EV_keep >= 0.
                v.decision = (old.ev_keep_bps < 0.0 || ev_new - old.ev_keep_bps > old.eps_bps) ? "REPLACE" : "KEEP";
            }
        }
        last_cancelled_.erase(found);
    }
    orders_[order.id] = state;
    return v;
}

ShadowValues ShadowState::on_report(const ExecutionReport& report, uint64_t now_us)
{
    const auto found = orders_.find(report.order_id);
    if (found == orders_.end()) return ShadowValues{};
    OrderState& order = found->second;
    const bool has_book = has_view(order.symbol);
    const double disp = has_book ? displayed(books_.at(order.symbol), order.side, order.price) : 0.0;
    const double own_before = own_at_level(order.symbol, order.side, order.price);

    auto finish = [&](double sweep_override) {
        ShadowValues v = base_values(order, now_us, disp, own_before);
        if (sweep_override >= 0.0) v.sweep = sweep_override;
        return v;
    };

    switch (report.exec_type)
    {
        case ExecType::Resting:
        {
            if (!order.acked)
            {
                order.acked = true;
                order.ack_ts_ms = report.ts;
                add_own(order.symbol, order.side, order.price, order.qty);
            }
            const double own_now = own_at_level(order.symbol, order.side, order.price);
            ShadowValues v = base_values(order, now_us, disp, own_now);
            order.last_ext_disp = feed_includes_own_ ? clamp_nonneg(disp - own_now) : clamp_nonneg(disp);
            return v;
        }
        case ExecType::Trade:
        {
            const double fill_qty = static_cast<double>(report.quantity);
            double same_ms = 0.0;
            const auto lt = level_trade_ms_.find(LevelKey{order.symbol, feed_side(order.side), price_key(order.price)});
            if (lt != level_trade_ms_.end() && lt->second.first == report.ts) same_ms = lt->second.second;
            // The face value at fill: the public sweep known so far + the part of our fill the public feed has not
            // counted at this millisecond (the fill report leads the public print by ~394 ms in live).
            const double sweep_row = order.sweep + std::max(0.0, fill_qty - same_ms);
            const double q_before_fill = order.last_trade_ts == report.ts ? order.q_before_ms : order.q_ahead;
            ShadowValues v = finish(sweep_row);
            v.queue_ahead = clamp_nonneg(q_before_fill);
            v.queue_share = (own_before + v.queue_ahead) > 0.0 ? own_before / (own_before + v.queue_ahead) : 0.0;
            if (fill_qty > 0.0)
            {
                order.remaining = clamp_nonneg(order.remaining - fill_qty);
                if (order.acked) add_own(order.symbol, order.side, order.price, -fill_qty);
                const double own_now = own_at_level(order.symbol, order.side, order.price);
                order.last_ext_disp = feed_includes_own_ ? clamp_nonneg(disp - own_now) : clamp_nonneg(disp);
            }
            return v;
        }
        case ExecType::PartialFill:
        {
            return finish(-1.0);
        }
        case ExecType::Filled:
        {
            ShadowValues v = finish(-1.0);
            if (order.remaining > 0.0 && order.acked) add_own(order.symbol, order.side, order.price, -order.remaining);
            orders_.erase(found);
            return v;
        }
        case ExecType::Cancelled:
        case ExecType::Rejected:
        {
            ShadowValues v = finish(-1.0);
            if (order.acked && order.remaining > 0.0)
                add_own(order.symbol, order.side, order.price, -order.remaining);
            orders_.erase(found);
            return v;
        }
    }
    return ShadowValues{};
}

ShadowValues ShadowState::on_cancel_request(uint64_t order_id, uint64_t now_us)
{
    const auto found = orders_.find(order_id);
    if (found == orders_.end()) return ShadowValues{};
    OrderState& order = found->second;
    ShadowValues v = ev_values(order, now_us);
    if (v.has_ev)
    {
        LastCancelled old;
        old.valid = true;
        old.symbol = order.symbol;
        old.side = order.side;
        old.q_ahead = order.q_ahead;
        old.edge_bps = edge_bps_for(order.symbol, order.side, order.price);
        old.ev_keep_bps = v.ev_keep_bps;
        old.eps_bps = v.eps_bps;
        old.ts_ms = now_us / 1000;
        last_cancelled_[cancel_key(order.symbol, order.side)] = old;
    }
    return v;
}

ShadowValues ShadowState::on_cancel_ack(uint64_t order_id, uint64_t now_us)
{
    // The recorder calls this on the cancel-request row only; a cancel acknowledgement is a report and is
    // handled by on_report(Cancelled).  Kept for symmetry: return the current state without mutating.
    const auto found = orders_.find(order_id);
    if (found == orders_.end()) return ShadowValues{};
    return base_values(found->second, now_us,
                       has_view(found->second.symbol)
                           ? displayed(books_.at(found->second.symbol), found->second.side, found->second.price)
                           : 0.0,
                       own_at_level(found->second.symbol, found->second.side, found->second.price));
}
