#include "lines/live_venue.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <sstream>
#include <thread>
#include <vector>

namespace
{
// The frames are space separated and small; a split on one space is the whole parser. Kept here rather than
// in a shared helper because nothing else in the tree speaks this protocol.
std::vector<std::string_view> fields_of(std::string_view frame)
{
    std::vector<std::string_view> fields;
    std::size_t start = 0;
    while (start <= frame.size())
    {
        const std::size_t space = frame.find(' ', start);
        if (space == std::string_view::npos)
        {
            fields.push_back(frame.substr(start));
            break;
        }
        fields.push_back(frame.substr(start, space - start));
        start = space + 1;
    }
    return fields;
}

bool parse_u64(std::string_view text, uint64_t& value)
{
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size();
}

bool parse_price(std::string_view text, double& value)
{
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size();
}

const char* side_token(exchange::Side side)
{
    return side == exchange::Side::Buy ? "B" : "S";
}

const char* tif_token(TimeInForce tif)
{
    switch (tif)
    {
        case TimeInForce::Ioc:
            return "Ioc";
        case TimeInForce::Fok:
            return "Fok";
        case TimeInForce::Gtc:
            break;
    }
    return "Gtc";
}

CancelReason cancel_reason_of(std::string_view text)
{
    if (text == "user") return CancelReason::User;
    if (text == "ioc") return CancelReason::Ioc;
    if (text == "fok") return CancelReason::Fok;
    if (text == "self_trade") return CancelReason::SelfTrade;
    if (text == "timeout") return CancelReason::Timeout;
    if (text == "post_only") return CancelReason::PostOnly;
    return CancelReason::Venue;
}
}  // namespace

void LiveVenue::send_order(const exchange::Order& order)
{
    // The adapter's own bounds, checked before anything is written. The pipeline's caps are about what the
    // strategy may ask for; these are about what this adapter is willing to put on a real wire. A close is the one
    // order the adapter must not refuse: it reduces the position the run is carrying, and a refused exit leaves that
    // position open -- the demo's passive session hit this at 65 orders against a cap of 20, and the exit never
    // reached the venue. The exemption covers every bound below, size and notional included: a live close is a
    // reduce-only market order carrying the whole position, which can exceed the per-order cap a quote was bounded
    // by, and refusing it would leave that position open for the sake of a bound the close exists to reduce. An
    // opening order is still refused by each bound and counted, so the pipeline turns it into a terminal rejection.
    if (!order.reduce_only && config_.max_orders != 0 && counters_.orders_sent >= config_.max_orders)
    {
        ++counters_.refused_by_adapter;
        ++counters_.cap_refused;
        session_cap_reached_ = true;
        return;
    }
    // The session cap above bounds what a whole run may place; this bounds how fast, which is the shape of the risk a
    // quoting strategy carries. Both are exempt for a close, and for the same reason: the exit must reach the venue.
    if (!order.reduce_only && config_.max_orders_per_second != 0)
    {
        const uint64_t now = order_clock_
                                 ? order_clock_()
                                 : static_cast<uint64_t>(
                                       std::chrono::duration_cast<std::chrono::microseconds>(
                                           std::chrono::steady_clock::now().time_since_epoch())
                                           .count());
        while (!recent_orders_.empty() && now >= recent_orders_.front() + 1'000'000)
            recent_orders_.pop_front();
        if (recent_orders_.size() >= config_.max_orders_per_second)
        {
            ++counters_.refused_by_adapter;
            ++counters_.rate_limited;
            return;
        }
        recent_orders_.push_back(now);
    }
    // The size and notional bounds are exempt for a close for the same reason as the two bounds above: the exit must
    // reach the venue, and its size is the whole position rather than a quote the strategy chose. An opening order
    // over either bound is still refused before the wire and counted.
    if (!order.reduce_only && config_.max_order_quantity != 0 && order.qty > config_.max_order_quantity)
    {
        ++counters_.refused_by_adapter;
        return;
    }
    // Priced with the accounting's own helper rather than `price * qty`: the engine's quantity is in scaled
    // units and a contract can carry a face value, so the product would be off by `quantity_scale` on one
    // instrument and by the multiplier on the next.
    if (!order.reduce_only && config_.max_order_notional_usd > 0.0 &&
        fill_notional_usd(config_.unit_notional_usd, config_.multiplier, order.price, order.qty,
                          config_.quantity_scale) > config_.max_order_notional_usd)
    {
        ++counters_.refused_by_adapter;
        return;
    }

    std::ostringstream frame;
    if (order.reduce_only)
    {
        // A close is a market order: the venue's book decides the price, and `reduceOnly` caps the size at the
        // position, so the engine's units (which may be a fraction of a contract) are sent as a whole-contract close
        // by the relay rather than as a limit that a wide book would refuse.
        frame << "CLOSE " << order.id << ' ' << order.symbol << ' ' << side_token(order.side) << ' '
              << order.qty;
    }
    else
    {
        // Add-liquidity-only is a word of its own in the order slot rather than a flag beside it: the relay turns it
        // into the venue's `ordType: post_only`, and a venue that declines such a quote answers in the same vocabulary
        // as the matcher cancelling it -- which is what `post_only_cancels` counts. Without the word the venue fills
        // the quote as a taker whenever its book has moved through the price on the way, and that fill is what the
        // flag was asked to prevent.
        frame << "ORDER " << order.id << ' ' << order.symbol << ' ' << side_token(order.side) << ' '
              << order.price << ' ' << order.qty << ' '
              << (order.post_only ? "PostOnly" : tif_token(order.time_in_force));
    }
    if (!transport_.send(frame.str()))
    {
        ++counters_.transport_failures;
        ++counters_.refused_by_adapter;
        return;
    }
    ++counters_.orders_sent;
    // The session budget is spent at this order, not at the first refusal after it. Latching here lets the pipeline
    // stop before the next quote is built and recorded; the close path above stays exempt and still reaches the venue.
    if (config_.max_orders != 0 && counters_.orders_sent >= config_.max_orders)
        session_cap_reached_ = true;
    // Kept until the order ends, because the venue's frames carry the id and nothing else. The size sent is what a
    // fill is measured against when it completes the order.
    sent_[order.id] = SentOrder{.owner = order.owner,
                                .symbol = order.symbol,
                                .side = order.side,
                                .time_in_force = order.time_in_force,
                                .ended = false,
                                .remaining = order.qty};
}

void LiveVenue::cancel_order(uint64_t order_id)
{
    std::string frame = "CANCEL " + std::to_string(order_id);
    if (!transport_.send(frame))
    {
        ++counters_.transport_failures;
        return;
    }
    ++counters_.cancels_sent;
}

bool LiveVenue::on_frame(std::string_view frame)
{
    const std::vector<std::string_view> fields = fields_of(frame);
    // Phase 3's two instrument-scoped answers, read before the old query block and kept in their own state. The tags
    // are distinct words: an old `PENDING`/`POSITION` answer never reaches these branches, and these never touch the
    // account-wide list or the old position snapshot, so the old frames keep their exact old meaning.
    if (!fields.empty() && fields[0] == "PENDING_INST")
    {
        if (fields.size() == 2 && fields[1] == "unavailable")
        {
            std::lock_guard<std::mutex> lock(query_mutex_);
            // An `unavailable` answer is still an answer: it moves the generation so a wait stops, and marks the set
            // stale so a caller cannot read the previous list as this instrument's working set.
            pending_inst_available_ = false;
            ++pending_inst_generation_;
            return true;
        }
        uint64_t count = 0;
        if (fields.size() < 2 || !parse_u64(fields[1], count) || fields.size() != count + 2)
        {
            ++counters_.frames_dropped;
            return false;
        }
        std::unordered_set<uint64_t> ids;
        ids.reserve(static_cast<std::size_t>(count));
        for (std::size_t index = 2; index < fields.size(); ++index)
        {
            uint64_t order_id = 0;
            if (!parse_u64(fields[index], order_id))
            {
                ++counters_.frames_dropped;
                return false;
            }
            ids.insert(order_id);
        }
        std::lock_guard<std::mutex> lock(query_mutex_);
        pending_inst_ = std::move(ids);
        pending_inst_available_ = true;
        ++pending_inst_generation_;
        ++counters_.pending_inst_answers;
        return true;
    }
    if (!fields.empty() && fields[0] == "POSITION_FULL")
    {
        if (fields.size() == 2 && fields[1] == "unavailable")
        {
            std::lock_guard<std::mutex> lock(query_mutex_);
            // Cleared, not kept: a value from an earlier answer would read as a fresh mark once generation moves.
            position_full_available_ = false;
            position_full_units_ = 0;
            position_full_units_per_coin_ = 0;
            position_full_coin_.clear();
            position_full_mark_ = 0.0;
            position_full_avg_ = 0.0;
            ++position_full_generation_;
            return true;
        }
        // The number, the convention, the mark, and optionally the venue's average entry: five fields without it, six
        // with it. The mark is required and must be a positive finite price -- the adopted start's USD bound and its
        // accounting basis both read it, and a missing mark is `unavailable`, never a zero to guess from.
        if (fields.size() != 5 && fields.size() != 6)
        {
            ++counters_.frames_dropped;
            return false;
        }
        std::int64_t units = 0;
        const auto parsed = std::from_chars(fields[1].data(), fields[1].data() + fields[1].size(), units);
        if (parsed.ec != std::errc{} || parsed.ptr != fields[1].data() + fields[1].size())
        {
            ++counters_.frames_dropped;
            return false;
        }
        std::int64_t units_per_coin = 0;
        const auto scale = std::from_chars(fields[2].data(), fields[2].data() + fields[2].size(), units_per_coin);
        if (scale.ec != std::errc{} || scale.ptr != fields[2].data() + fields[2].size() ||
            units_per_coin <= 0 || fields[3].empty())
        {
            ++counters_.frames_dropped;
            return false;
        }
        double mark_px = 0.0;
        if (!parse_price(fields[4], mark_px) || !(mark_px > 0.0) || !std::isfinite(mark_px))
        {
            ++counters_.frames_dropped;
            return false;
        }
        double avg_px = 0.0;
        if (fields.size() == 6 &&
            (!parse_price(fields[5], avg_px) || !(avg_px >= 0.0) || !std::isfinite(avg_px)))
        {
            ++counters_.frames_dropped;
            return false;
        }
        std::lock_guard<std::mutex> lock(query_mutex_);
        position_full_units_ = units;
        position_full_units_per_coin_ = units_per_coin;
        position_full_coin_ = std::string(fields[3]);
        position_full_mark_ = mark_px;
        position_full_avg_ = avg_px;
        position_full_available_ = true;
        ++position_full_generation_;
        ++counters_.position_full_answers;
        return true;
    }
    // The two query answers are about the account rather than about an order, so they carry no id and produce no
    // report. They are read before the order-id parse for exactly that reason.
    if (!fields.empty() && (fields[0] == "PENDING" || fields[0] == "EQUITY" || fields[0] == "POSITION"))
    {
        const bool pending = fields[0] == "PENDING";
        const bool position = fields[0] == "POSITION";
        if (fields.size() == 2 && fields[1] == "unavailable")
        {
            std::lock_guard<std::mutex> lock(query_mutex_);
            // An answer that cannot be given is still an answer: the generation moves so a wait stops, and the
            // previous answer is kept but marked stale -- a recovery must not read "could not ask" as "none working".
            if (pending)
            {
                pending_available_ = false;
                ++pending_generation_;
            }
            else if (position)
            {
                venue_position_units_.reset();
                venue_units_per_coin_ = 0;
                venue_coin_.clear();
                ++position_generation_;
            }
            else
            {
                venue_equity_usd_.reset();
                ++equity_generation_;
            }
            return true;
        }
        if (pending)
        {
            uint64_t count = 0;
            if (fields.size() < 2 || !parse_u64(fields[1], count) || fields.size() != count + 2)
            {
                ++counters_.frames_dropped;
                return false;
            }
            std::unordered_set<uint64_t> ids;
            ids.reserve(static_cast<std::size_t>(count));
            for (std::size_t index = 2; index < fields.size(); ++index)
            {
                uint64_t order_id = 0;
                if (!parse_u64(fields[index], order_id))
                {
                    ++counters_.frames_dropped;
                    return false;
                }
                ids.insert(order_id);
            }
            std::lock_guard<std::mutex> lock(query_mutex_);
            pending_ = std::move(ids);
            pending_complete_ = true;
            pending_available_ = true;
            ++pending_generation_;
            ++counters_.pending_answers;
            return true;
        }
        if (position)
        {
            // Two shapes. The number alone is what a relay that converts without stating its convention sends, and it
            // is kept as the number it is: `reconcile_position` reads no unit from it and says `unknown` rather than
            // agreeing with a ledger about a quantity whose unit it does not know. The four-field answer states the
            // convention -- engine units per coin and the coin -- which is what makes the two comparable.
            if (fields.size() != 2 && fields.size() != 4)
            {
                ++counters_.frames_dropped;
                return false;
            }
            std::int64_t units = 0;
            const auto parsed = std::from_chars(fields[1].data(), fields[1].data() + fields[1].size(), units);
            if (parsed.ec != std::errc{} || parsed.ptr != fields[1].data() + fields[1].size())
            {
                ++counters_.frames_dropped;
                return false;
            }
            std::int64_t units_per_coin = 0;
            if (fields.size() == 4)
            {
                const auto scale =
                    std::from_chars(fields[2].data(), fields[2].data() + fields[2].size(), units_per_coin);
                // A stated convention has to be a usable one: zero units per coin divides by nothing, and a coin name
                // that is not a name would take part in an equality that cannot mean anything.
                if (scale.ec != std::errc{} || scale.ptr != fields[2].data() + fields[2].size() ||
                    units_per_coin <= 0 || fields[3].empty())
                {
                    ++counters_.frames_dropped;
                    return false;
                }
            }
            std::lock_guard<std::mutex> lock(query_mutex_);
            venue_position_units_ = units;
            venue_units_per_coin_ = units_per_coin;
            venue_coin_ = fields.size() == 4 ? std::string(fields[3]) : std::string{};
            ++position_generation_;
            ++counters_.position_answers;
            return true;
        }
        double equity = 0.0;
        if (fields.size() != 2 || !parse_price(fields[1], equity))
        {
            ++counters_.frames_dropped;
            return false;
        }
        std::lock_guard<std::mutex> lock(query_mutex_);
        venue_equity_usd_ = equity;
        ++equity_generation_;
        ++counters_.equity_answers;
        return true;
    }
    if (fields.size() < 2)
    {
        ++counters_.frames_dropped;
        return false;
    }

    ExecutionReport report;
    uint64_t order_id = 0;
    if (!parse_u64(fields[1], order_id))
    {
        ++counters_.frames_dropped;
        return false;
    }
    report.order_id = order_id;
    // Owner, side, the symbol and the role are the sending order's, not the frame's: the pipeline books a fill
    // against its own owner, in the side the order was for, under the symbol the position is keyed by, and counts
    // maker and taker fills separately -- and the report's defaults are none of those. A missing symbol is not a
    // cosmetic gap: the position lands under the empty string, no mid is ever found for it, and the account
    // reports its cash as equity while the position is worth nothing -- which is what a live run did.
    const auto sent = sent_.find(order_id);
    if (sent != sent_.end())
    {
        report.owner = sent->second.owner;
        report.side = sent->second.side;
        report.symbol = sent->second.symbol;
    }

    const std::string_view kind = fields[0];
    if (kind == "ACK" && fields.size() >= 3)
    {
        uint64_t remaining = 0;
        if (!parse_u64(fields[2], remaining))
        {
            ++counters_.frames_dropped;
            return false;
        }
        report.exec_type = ExecType::Resting;
        report.quantity = remaining;
        // An acknowledgement is the venue saying the order is working now, so a complete set gains it without a
        // new query; a set that was never complete stays incomplete.
        std::lock_guard<std::mutex> lock(query_mutex_);
        if (pending_complete_) pending_.insert(order_id);
    }
    else if (kind == "FILL" && fields.size() >= 4)
    {
        // A fill for an order this adapter never sent cannot be attributed: its owner, side and symbol are the
        // order's, and booking it with the report's defaults is how the demo's session came back long on a position
        // the venue held short. Dropped and counted rather than guessed.
        if (sent == sent_.end())
        {
            ++counters_.frames_dropped;
            return false;
        }
        double price = 0.0;
        uint64_t quantity = 0;
        if (!parse_price(fields[2], price) || !parse_u64(fields[3], quantity))
        {
            ++counters_.frames_dropped;
            return false;
        }
        report.exec_type = ExecType::Trade;
        report.price = price;
        report.quantity = quantity;
        // The venue's own fee, when the frame carries one: the fifth field is the cost the venue booked, in the
        // quote currency, positive for a charge and negative for a rebate. It is the venue's number rather than a
        // rate this adapter applies, because the schedule is the venue's and the invoice is right there. A frame
        // with four fields keeps zero, which is what the simulated venue charges.
        if (fields.size() >= 5 && !parse_price(fields[4], report.fee))
        {
            ++counters_.frames_dropped;
            return false;
        }
        if (fields.size() > 6)
        {
            ++counters_.frames_dropped;
            return false;
        }
        // The venue's own role when the relay forwards one: OKX's `execType` (`M` rested, `T` took) is the sixth
        // field, and it is the role the account was actually charged by. A resting quote whose price the market had
        // moved through is filled as a taker, and the rule below would have booked that fill at the maker rate --
        // which is exactly the split the live fee decomposition could not answer. Without the field the rule stands:
        // a Gtc order rests, so a venue filling it is filling a maker, and an Ioc or Fok order is a taker by
        // definition. That is this adapter's rule rather than the venue's word, and it is what every live number
        // measured before the role was carried was booked under.
        if (fields.size() >= 6)
        {
            const std::string_view role = fields[5];
            if (role == "maker")
            {
                report.liquidity_role = LiquidityRole::Maker;
            }
            else if (role == "taker")
            {
                report.liquidity_role = LiquidityRole::Taker;
            }
            else
            {
                ++counters_.frames_dropped;
                return false;
            }
        }
        else
        {
            report.liquidity_role = sent->second.time_in_force != TimeInForce::Gtc ? LiquidityRole::Taker
                                                                                  : LiquidityRole::Maker;
        }
    }
    else if (kind == "CANCELED")
    {
        report.exec_type = ExecType::Cancelled;
        report.cancel_reason = fields.size() >= 3 ? cancel_reason_of(fields[2]) : CancelReason::Venue;
    }
    else if (kind == "REJECT")
    {
        report.exec_type = ExecType::Rejected;
        report.reject_reason = RejectReason::Venue;
        // The third field is the refusing side's own answer: `venue:51006` is the venue's `sCode` carried by the
        // relay, and `band` / `latch` is the relay refusing the order itself. `venue` alone -- what an older relay
        // sends -- keeps an empty detail, so an old frame is not a wrong one.
        if (fields.size() >= 3)
        {
            const std::string_view reason = fields[2];
            const std::size_t colon = reason.find(':');
            if (colon != std::string_view::npos)
                report.reject_detail = std::string(reason.substr(colon + 1));
            else if (reason != "venue")
                report.reject_detail = std::string(reason);
        }
        // The daily report's split (owner 2026-12-10): a cancel answer (`51400`, the order had already ended) is not
        // an order rejection; the `51016` class is the restart artifact and is counted apart so the report can show it
        // without failing the red line on it.
        if (report.reject_detail != "51400") ++counters_.venue_rejections;
        if (report.reject_detail == "51016") ++counters_.client_id_collisions;
    }
    else
    {
        ++counters_.frames_dropped;
        return false;
    }

    // An order's entry is kept for the whole session, whatever report ends it. The venue's cancel reply for a filled
    // order is `sCode 51400`, which the relay answers `REJECT`, and the fill that made the order unfillable arrives
    // after it: erasing on the cancel made the demo drop sixteen fills and end the session four contracts from the
    // venue. A reject from a placement is the same shape, so neither erases; the map is bounded by the orders a
    // session places, and no report is ever guessed from a missing entry (a fill without one is dropped and counted).
    const bool terminal = report.exec_type == ExecType::Cancelled || report.exec_type == ExecType::Rejected;
    if (terminal && sent != sent_.end() && sent->second.ended)
    {
        // The same ending, twice. The relay answers a cancel over its REST path and the private `orders` channel
        // reports the cancellation as well, so one cancel reached this adapter as two terminal frames; a run's
        // ledger counted the second as a report for an already-closed order, and its pending quantity was released
        // twice. The first report is the ending, the second is a duplicate, and a fill after the end is still
        // forwarded because that is the order's quantity rather than another ending.
        ++counters_.duplicate_reports;
        return true;
    }
    if (terminal && sent != sent_.end())
    {
        sent->second.ended = true;
        // The venue has said the order is over, so the working set drops it without waiting for a new query.
        std::lock_guard<std::mutex> lock(query_mutex_);
        pending_.erase(order_id);
    }
    // The frame carries no time, so the report is stamped here with the clock the run is on. Without it a
    // recorded live session's answers are all due at zero: `--replay-orders` then releases every one of them
    // at the first event, and a session that had an answer between two quotes replays as one that did not --
    // measured as a replay that diverges at the third order through a venue that refused every one.
    report.ts = report_clock_ ? report_clock_() : 0;
    ++counters_.reports_decoded;
    if (callback_) callback_(report);
    // A fill that completes the order ends it. The venue reports `state: filled` on its `orders` channel and neither
    // relay maps that state to a line, so before this an order that filled completely stayed open until a cancel for
    // it was refused: every live run read `audited_filled_orders=0` and closed those orders as cancelled or rejected.
    // The adapter knows the size it sent, so the fills reaching it is the fact. The fill is forwarded first, so the
    // account has the quantity before the audit closes; a fill that arrives after the end (a cancel raced it) is
    // still forwarded, and does not end the order a second time.
    if (report.exec_type == ExecType::Trade && sent != sent_.end() && !sent->second.ended)
    {
        const uint64_t executed = report.executed_quantity();
        sent->second.remaining = sent->second.remaining > executed ? sent->second.remaining - executed : 0;
        if (sent->second.remaining == 0)
        {
            sent->second.ended = true;
            {
                // The venue has no working order left, so the working set drops it without waiting for a new query.
                std::lock_guard<std::mutex> lock(query_mutex_);
                pending_.erase(order_id);
            }
            ExecutionReport filled;
            filled.order_id = order_id;
            filled.side = sent->second.side;
            filled.symbol = sent->second.symbol;
            filled.owner = sent->second.owner;
            filled.exec_type = ExecType::Filled;
            // A `Filled` report carries the order's remaining quantity, and there is none: the fill above is all of it.
            filled.quantity = 0;
            filled.ts = report.ts;
            ++counters_.reports_decoded;
            if (callback_) callback_(filled);
        }
    }
    return true;
}

bool LiveVenue::refresh_pending()
{
    uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(query_mutex_);
        generation = pending_generation_;
    }
    ++counters_.pending_queries;
    if (!transport_.send("PENDING"))
    {
        ++counters_.transport_failures;
        ++counters_.pending_failures;
        return false;
    }
    if (config_.query_timeout_ms > 0)
    {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(config_.query_timeout_ms);
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (query_pump_) query_pump_();
            {
                std::lock_guard<std::mutex> lock(query_mutex_);
                if (pending_generation_ != generation)
                {
                    // A list replaces the set; an `unavailable` answer leaves the previous one in place and says
                    // so through `pending_available_` and the return value.
                    if (pending_available_) return true;
                    ++counters_.pending_failures;
                    return false;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        // No answer inside the budget is the same fact as an `unavailable` one: nobody has told this client what the
        // venue holds. It is cleared here so `query_order` reports that, rather than answering the recovery from a list
        // that predates the question.
        std::lock_guard<std::mutex> lock(query_mutex_);
        pending_available_ = false;
    }
    ++counters_.pending_failures;
    return false;
}

bool LiveVenue::refresh_equity()
{
    ++counters_.equity_queries;
    // A lost request or answer is not a venue that cannot answer. The end of a run asks once, after the feed, and that
    // answer is the whole comparison, so the budget buys two attempts rather than one.
    const int attempts = config_.query_timeout_ms > 0 ? 2 : 1;
    const auto per_attempt = std::chrono::milliseconds(config_.query_timeout_ms / attempts);
    for (int attempt = 0; attempt < attempts; ++attempt)
    {
        uint64_t generation = 0;
        {
            std::lock_guard<std::mutex> lock(query_mutex_);
            generation = equity_generation_;
        }
        if (!transport_.send("EQUITY"))
        {
            ++counters_.transport_failures;
            ++counters_.equity_failures;
            return false;
        }
        if (config_.query_timeout_ms == 0) continue;
        const auto deadline = std::chrono::steady_clock::now() + per_attempt;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (query_pump_) query_pump_();
            {
                std::lock_guard<std::mutex> lock(query_mutex_);
                if (equity_generation_ != generation)
                {
                    if (venue_equity_usd_) return true;
                    ++counters_.equity_failures;
                    return false;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    ++counters_.equity_failures;
    return false;
}

std::optional<double> LiveVenue::venue_equity_usd() const
{
    std::lock_guard<std::mutex> lock(query_mutex_);
    return venue_equity_usd_;
}

bool LiveVenue::refresh_position()
{
    ++counters_.position_queries;
    // The same budget as the balance query, for the same reason: the end of a run asks once, and a lost frame is not a
    // venue that cannot answer.
    const int attempts = config_.query_timeout_ms > 0 ? 2 : 1;
    const auto per_attempt = std::chrono::milliseconds(config_.query_timeout_ms / attempts);
    for (int attempt = 0; attempt < attempts; ++attempt)
    {
        uint64_t generation = 0;
        {
            std::lock_guard<std::mutex> lock(query_mutex_);
            generation = position_generation_;
        }
        if (!transport_.send("POSITION"))
        {
            ++counters_.transport_failures;
            ++counters_.position_failures;
            return false;
        }
        if (config_.query_timeout_ms == 0) continue;
        const auto deadline = std::chrono::steady_clock::now() + per_attempt;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (query_pump_) query_pump_();
            {
                std::lock_guard<std::mutex> lock(query_mutex_);
                if (position_generation_ != generation)
                {
                    if (venue_position_units_) return true;
                    ++counters_.position_failures;
                    return false;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    ++counters_.position_failures;
    return false;
}

std::optional<std::int64_t> LiveVenue::venue_position() const
{
    std::lock_guard<std::mutex> lock(query_mutex_);
    return venue_position_units_;
}

std::int64_t LiveVenue::venue_units_per_coin() const
{
    std::lock_guard<std::mutex> lock(query_mutex_);
    return venue_units_per_coin_;
}

std::string LiveVenue::venue_coin() const
{
    std::lock_guard<std::mutex> lock(query_mutex_);
    return venue_coin_;
}

bool LiveVenue::refresh_pending_inst()
{
    uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(query_mutex_);
        generation = pending_inst_generation_;
    }
    ++counters_.pending_inst_queries;
    if (!transport_.send("PENDING_INST"))
    {
        ++counters_.transport_failures;
        ++counters_.pending_inst_failures;
        return false;
    }
    if (config_.query_timeout_ms > 0)
    {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(config_.query_timeout_ms);
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (query_pump_) query_pump_();
            {
                std::lock_guard<std::mutex> lock(query_mutex_);
                if (pending_inst_generation_ != generation)
                {
                    if (pending_inst_available_) return true;
                    ++counters_.pending_inst_failures;
                    return false;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        // No answer inside the budget: nobody has told this client what this instrument holds. Cleared so a caller
        // cannot read an older list as the answer to this question.
        std::lock_guard<std::mutex> lock(query_mutex_);
        pending_inst_available_ = false;
    }
    ++counters_.pending_inst_failures;
    return false;
}

std::optional<std::vector<uint64_t>> LiveVenue::pending_inst_ids() const
{
    std::lock_guard<std::mutex> lock(query_mutex_);
    if (!pending_inst_available_) return std::nullopt;
    std::vector<uint64_t> ids(pending_inst_.begin(), pending_inst_.end());
    std::sort(ids.begin(), ids.end());
    return ids;
}

bool LiveVenue::refresh_position_full()
{
    ++counters_.position_full_queries;
    // Like `refresh_position`: two attempts inside the query budget, because a lost frame is not a venue that cannot
    // answer. An `unavailable` answer is the venue's word and is not retried.
    const int attempts = config_.query_timeout_ms > 0 ? 2 : 1;
    const auto per_attempt = std::chrono::milliseconds(config_.query_timeout_ms / attempts);
    for (int attempt = 0; attempt < attempts; ++attempt)
    {
        uint64_t generation = 0;
        {
            std::lock_guard<std::mutex> lock(query_mutex_);
            generation = position_full_generation_;
        }
        if (!transport_.send("POSITION_FULL"))
        {
            ++counters_.transport_failures;
            ++counters_.position_full_failures;
            return false;
        }
        if (config_.query_timeout_ms == 0) continue;
        const auto deadline = std::chrono::steady_clock::now() + per_attempt;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (query_pump_) query_pump_();
            {
                std::lock_guard<std::mutex> lock(query_mutex_);
                if (position_full_generation_ != generation)
                {
                    if (position_full_available_) return true;
                    ++counters_.position_full_failures;
                    return false;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    ++counters_.position_full_failures;
    return false;
}

std::optional<LiveVenue::VenuePositionFull> LiveVenue::venue_position_full() const
{
    std::lock_guard<std::mutex> lock(query_mutex_);
    if (!position_full_available_) return std::nullopt;
    return VenuePositionFull{.units = position_full_units_,
                             .units_per_coin = position_full_units_per_coin_,
                             .coin = position_full_coin_,
                             .mark_px = position_full_mark_,
                             .avg_px = position_full_avg_};
}

OrderQuery LiveVenue::query_order(uint64_t order_id) const
{
    std::lock_guard<std::mutex> lock(query_mutex_);
    // The two negatives are different facts and the caller acts differently on them: an order the venue no longer holds
    // is resolved, while a venue that did not answer leaves the recovery blind -- and a session that starts on top of an
    // order nobody has looked at is the failure a `PENDING unavailable` used to become. The list a stale answer left
    // behind is not an answer to this question, so it is not read as one.
    if (!pending_available_) return OrderQuery::Unanswered;
    return pending_.count(order_id) != 0 ? OrderQuery::Working : OrderQuery::Unknown;
}
