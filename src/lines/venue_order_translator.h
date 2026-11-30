#pragma once
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "lines/venue_json.h"

// The order leg's one translation each way: the engine's `ORDER`/`CANCEL` lines become the venue's request object,
// and the venue's replies become the `ACK`/`FILL`/`CANCELED`/`REJECT` lines the adapter decodes. Both directions run
// on the same object because the state they share is the order's: a cancel needs the instrument an order was placed
// on, and the `orders` channel repeats a cumulative fill count that has to be booked once.
//
// This is the second slice of ADR 0006. The rules are the ones `tools/live/venue_relay.py` states and its self-test
// pins, ported rather than reinvented: a size below one contract is refused here, where the reason can name both
// numbers, rather than at the venue as a rejection; a price is rounded onto the venue's tick because one step off its
// grid is refused rather than corrected; and the venue's sizes are decimal strings, so a contract that fills in parts
// must not be read with an integer type.
class OrderError : public std::runtime_error
{
   public:
    using std::runtime_error::runtime_error;
};

// The three venue facts and the engine's scale that turn one into the other: one contract is `contract_size` of the
// coin, `quantity_scale` engine units are one of the coin, a price sits on `tick_size` and a size on `lot_size`.
struct OrderMapping
{
    double contract_size{0.01};
    std::uint64_t quantity_scale{1000000};
    double tick_size{0.1};
    std::int64_t lot_size{1};
};

class OrderTranslator
{
   public:
    // `inst_code` is the venue's internal code for the instrument (-1 when it is not sent). It is an operator's
    // reading, not something derived here: a wrong guess would be an order on the wrong contract.
    explicit OrderTranslator(std::string instrument, std::int64_t inst_code = -1, OrderMapping mapping = {})
        : instrument_(std::move(instrument)), inst_code_(inst_code), mapping_(mapping)
    {
    }

    // The engine's line as the JSON text the venue's `op: order` / `op: cancel-order` carries. Throws `OrderError`
    // naming the field it refused.
    std::string encode(std::string_view line);

    // The same line as the request's halves, for the transport that does not send a frame: the venue's placement route is
    // HTTP, and its body is exactly the `args[0]` object the websocket op would carry. Splitting the request here is what
    // keeps one translation across two transports -- ADR 0006's rule is one message, one translator.
    struct Request
    {
        std::string op;           // "order" or "cancel-order"
        std::string id;           // the engine's order id, which is also the venue's `clOrdId`
        std::string args_object;  // the `args[0]` object, exactly as the websocket op would carry it
        // The size sent, in the venue's contracts. The placement reply names the order but carries no `sz`, so an
        // acknowledgement has to be the size this client asked for rather than a zero the venue never said.
        double contracts{0.0};
        // The engine units the line carried. A close is sent as whole contracts rounded up, so its acknowledgement has
        // to be the units the engine asked to close rather than the venue's grid size.
        std::uint64_t units{0};
        // True when the request came from a CLOSE line: a market order with `reduceOnly` that closes the position.
        bool reduce_only{false};
    };
    Request request_of(std::string_view line);

    // The venue's message as the adapter's lines. Throws `OrderError` for a message it cannot attribute to an order.
    std::vector<std::string> decode(const Json& message);

    // One entry of an `orders` push: the fills it carries and the state it ends on. The envelope (`op`, `arg`) is the
    // session's business, so this is the method a caller that has already checked the channel uses -- and the one place
    // the cumulative counter is kept.
    std::vector<std::string> decode_orders_entry(const Json& entry);

    std::uint64_t units_of(double contracts) const;

    // The same conversion with a sign, for a quantity the venue reports as a decimal that can be negative: a short
    // position is the engine's negative quantity, and `units_of` cannot say which way a negative rounds.
    std::int64_t units_signed(double contracts) const;
    std::uint64_t contracts_for(std::uint64_t units) const;
    // The same conversion for a close, rounded up: a fractional position (0.95 of a contract) is closed by one
    // contract, and the venue's `reduceOnly` caps it at the position instead of flipping it.
    std::uint64_t contracts_to_close(std::uint64_t units) const;
    std::string price_on_tick(std::string_view text) const;

    // Messages that repeated a fill the engine had already been told about. A reconnect re-sends every live order's
    // state, so a session with a drop that reports zero here is the surprising case.
    std::uint64_t fills_deduplicated() const { return fills_deduplicated_; }
    const std::string& instrument() const { return instrument_; }
    // The engine units per coin the conversion was built with. The relay states this on its position answer, and the
    // engine compares it with its own run's scale: two processes converting the same fill can count different units,
    // and a comparison across two conventions is a number about nothing.
    std::uint64_t quantity_scale() const { return mapping_.quantity_scale; }

   private:
    struct Known
    {
        std::string symbol;
        std::uint64_t units{0};
        std::uint64_t contracts{0};
        // The order asked to add liquidity only. Kept because the venue's answer to such an order has to be read as
        // the decline it is: a venue-side cancel of it -- with no cancel this client asked for -- is the quote that
        // would have traded, which is the fact the engine counts under `post_only_cancels` and the matcher reports as a
        // cancel with that reason.
        bool post_only{false};
        // This client asked the venue to cancel the order. It is the only witness that separates the two endings a
        // post-only order can have, because the venue's channel carries no reason of its own. Measured 2026-11-30:
        // without it every cancel of a post-only order was reported as a venue refusal, and the live window of
        // 2026-11-29 read 682 refusals in 738 orders with 679 cancels requested -- 738 = 682 + 56 fills, which is the
        // decomposition that says the 682 were our own re-quotes. A cancel whose write failed still sets it, so the
        // error is an undercount of venue refusals rather than a claim the venue never made.
        bool cancel_requested{false};
        double filled{0.0};
        bool terminal{false};
        // A close's acknowledgement is the engine's units, not the venue's rounded-up contract count.
        bool close{false};
    };

    std::string instrument_;
    std::int64_t inst_code_{-1};
    OrderMapping mapping_;
    std::unordered_map<std::string, Known> orders_;
    std::uint64_t fills_deduplicated_{0};
};
