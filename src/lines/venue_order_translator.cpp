#include "lines/venue_order_translator.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <sstream>

namespace
{
std::vector<std::string_view> split_fields(std::string_view line)
{
    std::vector<std::string_view> fields;
    std::size_t start = 0;
    while (start <= line.size())
    {
        const std::size_t space = line.find(' ', start);
        if (space == std::string_view::npos)
        {
            if (start < line.size()) fields.push_back(line.substr(start));
            break;
        }
        if (space > start) fields.push_back(line.substr(start, space - start));
        start = space + 1;
    }
    return fields;
}

bool all_digits(std::string_view text)
{
    if (text.empty()) return false;
    for (const char c : text)
        if (c < '0' || c > '9') return false;
    return true;
}

// The engine's one order-kind slot as the venue's `ordType`. A plain `limit` is the default because that is what a
// resting quote is; the other three are words the venue acts on, and a relay that sent them all as `limit` would turn
// an IOC into a quote that rests and an add-liquidity-only order into the taker fill it exists to prevent.
const char* ord_type_token(std::string_view tif)
{
    if (tif == "PostOnly") return "post_only";
    if (tif == "Ioc") return "ioc";
    if (tif == "Fok") return "fok";
    return "limit";
}

double positive(std::string_view text, const char* what)
{
    std::string copy(text);
    char* end = nullptr;
    const double value = std::strtod(copy.c_str(), &end);
    if (end == copy.c_str() || *end != '\0')
        throw OrderError(std::string(what) + " '" + copy + "' is not a number");
    if (!(value > 0.0)) throw OrderError(std::string(what) + " '" + copy + "' is not positive");
    return value;
}
}  // namespace

std::uint64_t OrderTranslator::units_of(double contracts) const
{
    // The venue's contracts as engine units -- the market decoder's amount read the other way.
    return static_cast<std::uint64_t>(
        std::llround(contracts * mapping_.contract_size * static_cast<double>(mapping_.quantity_scale)));
}

std::int64_t OrderTranslator::units_signed(double contracts) const
{
    // A position, which is signed: the venue writes a short as a negative decimal, and the ledger's quantity is
    // negative too, so the sign is carried rather than lost.
    return static_cast<std::int64_t>(
        std::llround(contracts * mapping_.contract_size * static_cast<double>(mapping_.quantity_scale)));
}

std::uint64_t OrderTranslator::contracts_for(std::uint64_t units) const
{
    // Rounded down rather than to nearest: a size above what the strategy asked for is the direction that turns a
    // demonstration into a position. A size that rounds to nothing is refused here, where both numbers can be named.
    const double per_contract = mapping_.contract_size * static_cast<double>(mapping_.quantity_scale);
    auto contracts = static_cast<std::int64_t>(std::floor(static_cast<double>(units) / per_contract));
    if (mapping_.lot_size > 1) contracts -= contracts % mapping_.lot_size;
    if (contracts <= 0)
    {
        std::ostringstream message;
        message << "quantity " << units << " engine units is "
                << (static_cast<double>(units) / static_cast<double>(mapping_.quantity_scale))
                << " of the coin, below one contract of " << mapping_.contract_size << " (" << per_contract
                << " units), so there is nothing to place";
        throw OrderError(message.str());
    }
    return static_cast<std::uint64_t>(contracts);
}

std::uint64_t OrderTranslator::contracts_to_close(std::uint64_t units) const
{
    // Rounded up, unlike `contracts_for`: a close has to cover the position it is closing, and a fractional position
    // (9,500 units = 0.95 of a contract) has no whole-contract size below it. One contract with `reduceOnly` is the
    // smallest order the venue accepts, and the venue caps it at the position, so the round-up cannot open a new one.
    const double per_contract = mapping_.contract_size * static_cast<double>(mapping_.quantity_scale);
    if (units == 0 || !(per_contract > 0.0)) return 0;
    auto contracts = static_cast<std::uint64_t>(std::ceil(static_cast<double>(units) / per_contract));
    if (mapping_.lot_size > 1)
    {
        const auto lot = static_cast<std::uint64_t>(mapping_.lot_size);
        contracts = ((contracts + lot - 1) / lot) * lot;
    }
    return contracts;
}

std::string OrderTranslator::price_on_tick(std::string_view text) const
{
    // The engine's double can carry digits the venue's grid does not have, and a price one step off it is refused
    // rather than rounded by the venue. Nearest step, which is the smallest change the venue can represent.
    const double step = mapping_.tick_size;
    const double price = positive(text, "price");
    const double steps = std::round(price / step);
    int decimals = 0;
    if (step < 1.0) decimals = std::max(0, -static_cast<int>(std::floor(std::log10(step))));
    std::ostringstream out;
    out.setf(std::ios::fixed);
    out.precision(decimals);
    out << steps * step;
    return out.str();
}

std::string OrderTranslator::encode(std::string_view line)
{
    const Request request = request_of(line);
    return R"({"id":")" + request.id + R"(","op":")" + request.op + R"(","args":[)" + request.args_object + "]}";
}

OrderTranslator::Request OrderTranslator::request_of(std::string_view line)
{
    const std::vector<std::string_view> fields = split_fields(line);
    if (fields.empty()) throw OrderError("the line is empty");

    if (fields[0] == "ORDER")
    {
        if (fields.size() != 7)
            throw OrderError("an order line has seven fields and this one has " +
                             std::to_string(fields.size()));
        const std::string_view cl_ord_id = fields[1];
        const std::string_view side = fields[3];
        const std::string_view quantity = fields[5];
        const std::string_view tif = fields[6];
        if (!all_digits(cl_ord_id))
            throw OrderError("the order id '" + std::string(cl_ord_id) + "' is not a number");
        if (side != "B" && side != "S")
            throw OrderError("side '" + std::string(side) + "' is not B or S");
        const double price = positive(fields[4], "price");
        (void)price;
        if (!all_digits(quantity) || std::strtoull(std::string(quantity).c_str(), nullptr, 10) == 0)
            throw OrderError("quantity '" + std::string(quantity) + "' is not a positive integer");
        // `PostOnly` sits in the time-in-force slot because the engine's line has one field for "which kind of order
        // is this", and add-liquidity-only is the one kind the venue has to be told about: sent as a plain limit, an
        // order whose price the market has already gone through is filled as a taker, and the flag exists to stop that.
        if (tif != "Gtc" && tif != "Ioc" && tif != "Fok" && tif != "PostOnly")
            throw OrderError("time in force '" + std::string(tif) + "' is not Gtc, Ioc, Fok or PostOnly");

        const auto units = static_cast<std::uint64_t>(std::strtoull(std::string(quantity).c_str(), nullptr, 10));
        const std::uint64_t contracts = contracts_for(units);
        orders_[std::string(cl_ord_id)] =
            Known{.symbol = std::string(fields[2]), .units = units, .contracts = contracts,
                  .post_only = tif == "PostOnly"};
        // OKX's shape for a limit order, with both numbers on the venue's grid. The instrument is the relay's, not the
        // engine's: the replay runs on whatever its book came from, and the venue only knows its own name for the thing.
        std::ostringstream args;
        args << R"({"instId":")" << instrument_ << R"(","tdMode":"cross","side":")"
             << (side == "B" ? "buy" : "sell") << R"(","ordType":")"
             << ord_type_token(tif) << R"(","px":")" << price_on_tick(fields[4])
             << R"(","sz":")" << contracts << R"(","clOrdId":")" << cl_ord_id << '"';
        if (inst_code_ >= 0) args << R"(,"instIdCode":)" << inst_code_;
        args << '}';
        return Request{.op = "order", .id = std::string(cl_ord_id), .args_object = args.str(),
                       .contracts = static_cast<double>(contracts)};
    }

    if (fields[0] == "CLOSE")
    {
        if (fields.size() != 5)
            throw OrderError("a close line has five fields and this one has " +
                             std::to_string(fields.size()));
        const std::string_view cl_ord_id = fields[1];
        const std::string_view side = fields[3];
        const std::string_view quantity = fields[4];
        if (!all_digits(cl_ord_id))
            throw OrderError("the order id '" + std::string(cl_ord_id) + "' is not a number");
        if (side != "B" && side != "S")
            throw OrderError("side '" + std::string(side) + "' is not B or S");
        if (!all_digits(quantity) || std::strtoull(std::string(quantity).c_str(), nullptr, 10) == 0)
            throw OrderError("quantity '" + std::string(quantity) + "' is not a positive integer");

        const auto units = static_cast<std::uint64_t>(std::strtoull(std::string(quantity).c_str(), nullptr, 10));
        const std::uint64_t contracts = contracts_to_close(units);
        if (contracts == 0) throw OrderError("a close of " + std::string(quantity) + " units has no contract");
        orders_[std::string(cl_ord_id)] = Known{.symbol = std::string(fields[2]),
                                                .units = units,
                                                .contracts = contracts,
                                                .close = true};
        // A market order with `reduceOnly` and no price: the venue's book decides the fill, and the flag caps the
        // whole-contract size at the position so the round-up cannot flip a fractional one.
        std::ostringstream args;
        args << R"({"instId":")" << instrument_ << R"(","tdMode":"cross","side":")"
             << (side == "B" ? "buy" : "sell") << R"(","ordType":"market","sz":")" << contracts
             << R"(","reduceOnly":true,"clOrdId":")" << cl_ord_id << '"';
        if (inst_code_ >= 0) args << R"(,"instIdCode":)" << inst_code_;
        args << '}';
        return Request{.op = "order", .id = std::string(cl_ord_id), .args_object = args.str(),
                       .contracts = static_cast<double>(contracts), .units = units, .reduce_only = true};
    }

    if (fields[0] == "CANCEL")
    {
        if (fields.size() != 2)
            throw OrderError("a cancel line has two fields and this one has " +
                             std::to_string(fields.size()));
        const std::string_view cl_ord_id = fields[1];
        if (!all_digits(cl_ord_id))
            throw OrderError("the order id '" + std::string(cl_ord_id) + "' is not a number");
        std::ostringstream args;
        args << R"({"instId":")" << instrument_ << R"(","clOrdId":")" << cl_ord_id << '"';
        if (inst_code_ >= 0) args << R"(,"instIdCode":)" << inst_code_;
        args << '}';
        // The witness the venue's answer is read against: a cancel that left this process is this client's ending,
        // and only a cancel nobody here asked for is the venue declining a marketable quote.
        orders_[std::string(cl_ord_id)].cancel_requested = true;
        return Request{.op = "cancel-order", .id = std::string(cl_ord_id), .args_object = args.str()};
    }

    throw OrderError("'" + std::string(fields[0]) + "' is not an order or a cancel");
}

std::vector<std::string> OrderTranslator::decode(const Json& message)
{
    if (message.type != Json::Type::Object) throw OrderError("a venue message is not an object");
    const Json* op = message.find("op");
    const std::string operation = op != nullptr ? op->as_text() : std::string();

    // A request the venue refused answers at the top level with an empty `data` list, so a decoder that only read the
    // entries would turn "parameter id can not be empty" into a silence the engine reads as a venue that ignored it.
    if (operation == "order" || operation == "cancel-order")
    {
        const Json* code = message.find("code");
        const std::string code_text = code != nullptr ? code->as_text() : std::string("0");
        if (code_text != "0")
        {
            const Json* id = message.find("id");
            const std::string order_id = id != nullptr ? id->as_text() : std::string();
            if (!all_digits(order_id))
                throw OrderError("the venue refused a request without an id the engine knows");
            return {"REJECT " + order_id + " venue:" + code_text};
        }
    }

    const Json* arg = message.find("arg");
    const Json* channel_field = arg != nullptr ? arg->find("channel") : nullptr;
    const std::string channel = channel_field != nullptr ? channel_field->as_text() : std::string();

    std::vector<std::string> lines;
    const Json* data = message.find("data");
    if (data == nullptr) return lines;
    for (const Json& entry : data->items)
    {
        const Json* id_field = entry.find("clOrdId");
        const std::string cl_ord_id = id_field != nullptr ? id_field->as_text() : std::string();
        if (!all_digits(cl_ord_id))
            throw OrderError("the venue's message carries no order id the engine knows");

        if (operation == "order")
        {
            const Json* s_code = entry.find("sCode");
            if (s_code != nullptr && s_code->as_text() != "0")
            {
                // The venue's own sub-code rides with the refusal (`51006` is its price band), which is what the
                // record's reason column reads back: `venue` says who refused, the code says why.
                lines.push_back("REJECT " + cl_ord_id + " venue:" + s_code->as_text());
                continue;
            }
            Known& known = orders_[cl_ord_id];
            const Json* sz = entry.find("sz");
            const double placed = sz != nullptr ? sz->as_double() : static_cast<double>(known.contracts);
            known.contracts = static_cast<std::uint64_t>(std::llround(placed));
            // An acknowledgement says what is still working. The cumulative it carries is the venue's count, not one
            // the engine has booked -- an ACK is not a fill -- so it is not recorded as delivered: the `orders` push
            // that follows reports the same counter, and that is where the fill is booked, once.
            const Json* already = entry.find("accFillSz");
            const double filled = already != nullptr ? already->as_double() : 0.0;
            // A close's acknowledgement is the units the engine asked to close -- the venue's size was rounded up to
            // its grid -- while a normal order's is the venue's own placement, as before.
            const std::uint64_t remaining = known.close
                ? (known.units > units_of(filled) ? known.units - units_of(filled) : 0)
                : units_of(std::max(placed - filled, 0.0));
            lines.push_back("ACK " + cl_ord_id + " " + std::to_string(remaining));
            continue;
        }

        if (operation == "cancel-order")
        {
            // The acknowledgement of a cancel is the venue saying it will act; the state message that follows is the
            // order ending, and that is the one that becomes CANCELED.
            const Json* s_code = entry.find("sCode");
            if (s_code != nullptr && s_code->as_text() != "0")
                lines.push_back("REJECT " + cl_ord_id + " venue:" + s_code->as_text());
            continue;
        }

        if (channel != "orders")
            throw OrderError("the venue's message is not one this channel knows");

        // A stream of states, not of events: the venue re-sends an order's current state on every change and again
        // after a reconnect, and `accFillSz` is cumulative over the order's life. One fill per increment of it, so a
        // repeated state is not a second fill and a reconnect is not a second session.
        for (const std::string& line : decode_orders_entry(entry)) lines.push_back(line);
    }
    return lines;
}

std::vector<std::string> OrderTranslator::decode_orders_entry(const Json& entry)
{
    std::vector<std::string> lines;
    const Json* id_field = entry.find("clOrdId");
    const std::string cl_ord_id = id_field != nullptr ? id_field->as_text() : std::string();
    if (!all_digits(cl_ord_id))
        throw OrderError("the venue's message carries no order id the engine knows");
    Known& known = orders_[cl_ord_id];
    {
        const double previous = known.filled;
        const Json* reported = entry.find("accFillSz");
        double cumulative = previous;
        if (reported != nullptr && !(reported->is_string() && reported->text.empty()))
            cumulative = reported->as_double();
        // A tolerance rather than an exact compare: the venue formats these itself, and a re-sent "0.45" must read as
        // the repeat it is rather than as a count that went backwards.
        if (cumulative < previous - 1e-9)
            throw OrderError("the venue's fill count for order " + cl_ord_id + " went backwards");
        const double increment = cumulative - previous;
        const Json* fill_price = entry.find("fillPx");
        bool emitted = false;
        if (increment > 0.0 && fill_price != nullptr && !fill_price->as_text().empty())
        {
            std::string line = "FILL " + cl_ord_id + " " + fill_price->as_text() + " " +
                               std::to_string(units_of(increment));
            // The venue's own charge: `fillFee` is this fill's and `fee` the order's cumulative, both negative when
            // the venue takes money, and the engine books a cost as positive. A rebate then arrives negative.
            const Json* fee = entry.find("fillFee");
            if (fee == nullptr) fee = entry.find("fee");
            const bool has_fee = fee != nullptr && !(fee->is_string() && fee->text.empty());
            if (has_fee)
            {
                char cost[40];
                std::snprintf(cost, sizeof(cost), " %.10g", -fee->as_double());
                line += cost;
            }
            // The venue's own role, when it reports one: OKX's `execType` is `M` for a fill that rested and `T` for
            // one that took, and that is the venue's word where an order's time in force is only this process's rule.
            // It rides as the sixth field, so a fill with no fee states a zero to keep the position -- the role is
            // what picks the fee the account is charged, and a field that shifted would charge the wrong rate.
            const Json* exec = entry.find("execType");
            const std::string exec_text = exec != nullptr ? exec->as_text() : std::string();
            if (exec_text == "M" || exec_text == "T")
            {
                if (!has_fee) line += " 0";
                line += exec_text == "M" ? " maker" : " taker";
            }
            lines.push_back(line);
            known.filled = cumulative;
            emitted = true;
        }
        const Json* state = entry.find("state");
        const std::string state_text = state != nullptr ? state->as_text() : std::string();
        if (state_text == "canceled" && !known.terminal)
        {
            // Who ended it, which is the only thing this field can be read as. A post-only order cancelled by the
            // venue with no cancel of ours in flight is the fill the venue declined -- the same fact the matcher
            // reports as `CancelReason::PostOnly`, which is why one counter can read both modes. A post-only order
            // this client asked the venue to cancel is the common case and is not a refusal: the venue's channel
            // carries no reason of its own, so the cancel we sent is the witness (measured 2026-11-30, when the
            // order's own type alone made 682 of a live window's 679 cancels read as venue refusals).
            const bool venue_declined = known.post_only && !known.cancel_requested;
            lines.push_back("CANCELED " + cl_ord_id + (venue_declined ? " post_only" : " user"));
            known.terminal = true;
            emitted = true;
        }
        else if (state_text == "rejected" && !known.terminal)
        {
            const Json* s_code = entry.find("sCode");
            lines.push_back("REJECT " + cl_ord_id + " venue:" +
                            (s_code != nullptr ? s_code->as_text() : std::string{}));
            known.terminal = true;
            emitted = true;
        }
        else if (state_text == "filled")
        {
            known.terminal = true;
        }
        if (!emitted) ++fills_deduplicated_;
    }
    return lines;
}
