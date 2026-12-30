// `LiveVenue` is the adapter ADR 0005 describes: an `IMatchingEngine` whose orders leave over a wire. The wire
// is injected, so everything below runs with a recorder in its place -- no socket, no venue, no market data --
// which is what makes this the first step rather than the last.
//
// What it pins: the frame an order becomes, the bounds the adapter enforces itself (the session cap, the rate, the
// order size and the notional), a wire that refuses, the four replies a venue can send mapped onto the reports the rest
// of the tree already understands, and the two cases the live venue produced later: an ending it reports twice and a
// fill that arrives after the ending.

#include <cassert>
#include <cstdint>
#include <string>
#include <vector>

#include "app/heartbeat.h"
#include "app/runtime_state.h"
#include "lines/live_venue.h"

namespace
{
class RecordingTransport : public IVenueTransport
{
  public:
    bool send(std::string_view frame) override
    {
        if (fail_next)
        {
            fail_next = false;
            return false;
        }
        frames.emplace_back(frame);
        return true;
    }

    std::vector<std::string> frames;
    bool fail_next{false};
};

exchange::Order make_order(uint64_t id, exchange::Side side, double price, uint64_t qty,
                           TimeInForce tif = TimeInForce::Gtc)
{
    exchange::Order order;
    order.id = id;
    order.symbol = "BTC-PERPETUAL";
    order.side = side;
    order.type = exchange::OrderType::Limit;
    order.price = price;
    order.qty = qty;
    order.remaining = qty;
    order.ts = 1;
    order.time_in_force = tif;
    return order;
}
}  // namespace

int main()
{
    // An order becomes one frame, in the adapter's own protocol, and it is counted once.
    {
        RecordingTransport wire;
        LiveVenue venue(wire);
        venue.send_order(make_order(7, exchange::Side::Buy, 6421.5, 10));
        assert(wire.frames.size() == 1);
        assert(wire.frames[0] == "ORDER 7 BTC-PERPETUAL B 6421.5 10 Gtc");
        assert(venue.counters().orders_sent == 1);
    }

    // The time in force travels with the order, because a venue that honours IOC and one that ignores it are
    // two different venues and the strategy's behaviour depends on which it got.
    {
        RecordingTransport wire;
        LiveVenue venue(wire);
        venue.send_order(make_order(8, exchange::Side::Sell, 99.5, 3, TimeInForce::Ioc));
        assert(wire.frames.size() == 1);
        assert(wire.frames[0] == "ORDER 8 BTC-PERPETUAL S 99.5 3 Ioc");
    }

    // A reduce-only order is a close: the frame carries no price, because the venue's book decides the fill, and the
    // round-up to a whole contract and the `reduceOnly` flag are the relay's translation rather than this adapter's.
    {
        RecordingTransport wire;
        LiveVenue venue(wire);
        exchange::Order close = make_order(11, exchange::Side::Sell, 0.0, 9500);
        close.reduce_only = true;
        venue.send_order(close);
        assert(wire.frames.size() == 1);
        assert(wire.frames[0] == "CLOSE 11 BTC-PERPETUAL S 9500");
        assert(venue.counters().orders_sent == 1);
    }

    // A cancel is one frame and its own counter: a cancel the venue never received and an order that was never
    // sent are different failures, and a single counter would hide one behind the other.
    {
        RecordingTransport wire;
        LiveVenue venue(wire);
        venue.cancel_order(7);
        assert(wire.frames.size() == 1 && wire.frames[0] == "CANCEL 7");
        assert(venue.counters().cancels_sent == 1);
        assert(venue.counters().orders_sent == 0);
    }

    // Add-liquidity-only is a word the relay reads, so the venue is told about it: an order that asked for it
    // carries `PostOnly` where its time in force would be. The translation is asserted because a flag the venue never
    // sees is a flag that did nothing, which is what this one was until the word existed.
    {
        RecordingTransport wire;
        LiveVenue venue(wire);
        exchange::Order add_only = make_order(9, exchange::Side::Buy, 6421.5, 10000);
        add_only.post_only = true;
        venue.send_order(add_only);
        assert(wire.frames.size() == 1);
        assert(wire.frames.back() == "ORDER 9 BTC-PERPETUAL B 6421.5 10000 PostOnly");
    }

    // The adapter's own order bound refuses before the wire, and it refuses silently: the point is that the
    // order never leaves this process.
    {
        RecordingTransport wire;
        LiveVenue venue(wire, LiveVenueConfig{.max_orders = 1});
        venue.send_order(make_order(1, exchange::Side::Buy, 10.0, 1));
        venue.send_order(make_order(2, exchange::Side::Buy, 10.0, 1));
        assert(wire.frames.size() == 1);
        assert(venue.counters().orders_sent == 1);
        assert(venue.counters().refused_by_adapter == 1);
        // A close is not refused by the count cap: it is the exit, and a refused exit leaves the position open.
        exchange::Order close = make_order(3, exchange::Side::Buy, 0.0, 10);
        close.reduce_only = true;
        venue.send_order(close);
        assert(wire.frames.size() == 2);
        assert(wire.frames.back() == "CLOSE 3 BTC-PERPETUAL B 10");
        assert(venue.counters().orders_sent == 2);
        assert(venue.counters().refused_by_adapter == 1);
        // The session budget is a latch, latched when it is spent and not only when a later order is refused: the
        // pipeline's order loop reads it before building another submission. The cap branch also counts the refusal
        // apart as `cap_refused`, and the close that was exempt still went out after the latch.
        assert(venue.session_cap_reached());
        assert(venue.counters().cap_refused == 1);
        assert(venue.counters().rate_limited == 0);
    }

    // The latch at the moment the last allowed order is sent: two orders against a budget of two leave the latch set
    // with zero refusals, which is why the heartbeat and the report read `orders_sent`/`max_orders` beside the state.
    // A budget of zero disables both the cap and the latch, and a quantity/notional/rate refusal does not spend it.
    {
        RecordingTransport wire;
        LiveVenue venue(wire, LiveVenueConfig{.max_orders = 2});
        assert(!venue.session_cap_reached());
        venue.send_order(make_order(1, exchange::Side::Buy, 10.0, 1));
        assert(!venue.session_cap_reached());
        venue.send_order(make_order(2, exchange::Side::Buy, 10.0, 1));
        assert(venue.session_cap_reached());
        assert(venue.counters().orders_sent == 2);
        assert(venue.counters().refused_by_adapter == 0);
        assert(venue.counters().cap_refused == 0);
        venue.send_order(make_order(3, exchange::Side::Buy, 10.0, 1));
        assert(wire.frames.size() == 2);
        assert(venue.counters().cap_refused == 1);
        exchange::Order close = make_order(4, exchange::Side::Buy, 0.0, 5);
        close.reduce_only = true;
        venue.send_order(close);
        assert(wire.frames.size() == 3);
        assert(wire.frames.back() == "CLOSE 4 BTC-PERPETUAL B 5");
        assert(venue.counters().orders_sent == 3);
    }
    {
        RecordingTransport wire;
        LiveVenue venue(wire, LiveVenueConfig{.max_orders = 0, .max_order_quantity = 10,
                                              .max_order_notional_usd = 1000.0});
        venue.send_order(make_order(1, exchange::Side::Buy, 10.0, 1));
        venue.send_order(make_order(2, exchange::Side::Buy, 10.0, 11));
        venue.send_order(make_order(3, exchange::Side::Buy, 1000.0, 2));
        assert(wire.frames.size() == 1);
        assert(venue.counters().refused_by_adapter == 2);
        assert(!venue.session_cap_reached());
    }

    // The size bound is separate from the count bound: a strategy that sends three orders of a thousand units
    // each is inside the first and outside this one.
    {
        RecordingTransport wire;
        LiveVenue venue(wire, LiveVenueConfig{.max_order_quantity = 100});
        venue.send_order(make_order(1, exchange::Side::Buy, 10.0, 100));
        venue.send_order(make_order(2, exchange::Side::Buy, 10.0, 101));
        assert(wire.frames.size() == 1);
        assert(venue.counters().orders_sent == 1);
        assert(venue.counters().refused_by_adapter == 1);
    }

    // The notional bound is the one a reader can price, and it is computed with the helper the ledger books with: a
    // thousand dollars of cap takes an order worth exactly that and refuses the next unit of size.
    {
        RecordingTransport wire;
        LiveVenue venue(wire, LiveVenueConfig{.max_order_notional_usd = 1000.0});
        venue.send_order(make_order(1, exchange::Side::Buy, 10.0, 100));
        venue.send_order(make_order(2, exchange::Side::Buy, 10.0, 101));
        assert(wire.frames.size() == 1);
        assert(venue.counters().orders_sent == 1);
        assert(venue.counters().refused_by_adapter == 1);
    }

    // ...and the engine's own scale is part of that arithmetic, which is what `price * qty` would have got wrong:
    // twenty million units of a one-millionth-scale instrument at a price of ten is 200 USD, not 200 million.
    {
        RecordingTransport wire;
        LiveVenue venue(wire, LiveVenueConfig{.max_order_notional_usd = 100.0, .quantity_scale = 1000000});
        venue.send_order(make_order(3, exchange::Side::Buy, 10.0, 20000000));
        assert(wire.frames.empty());
        assert(venue.counters().refused_by_adapter == 1);
    }

    // A reduce-only close is exempt from both size caps, as it is from the session and rate caps: a live exit carries
    // the whole position, which may legitimately exceed an operator's per-order bound. Each cap is shown binding on
    // its own (one close is above the quantity cap only, the other above the notional cap only), and an opening order
    // above either is still refused before the wire and counted for the pipeline's terminal rejection.
    {
        RecordingTransport wire;
        LiveVenue venue(wire, LiveVenueConfig{.max_order_quantity = 10, .max_order_notional_usd = 100.0});
        exchange::Order close_over_quantity = make_order(80, exchange::Side::Sell, 0.0, 1000);
        close_over_quantity.reduce_only = true;
        venue.send_order(close_over_quantity);
        assert(wire.frames.size() == 1);
        assert(wire.frames.back() == "CLOSE 80 BTC-PERPETUAL S 1000");
        // A close frame carries no price, but the order carries one here so the notional term would be 200 USD
        // (above the 100 cap) if the exemption were missing; the quantity is inside the cap.
        exchange::Order close_over_notional = make_order(81, exchange::Side::Sell, 20.0, 10);
        close_over_notional.reduce_only = true;
        venue.send_order(close_over_notional);
        assert(wire.frames.size() == 2);
        assert(wire.frames.back() == "CLOSE 81 BTC-PERPETUAL S 10");
        assert(venue.counters().orders_sent == 2);
        assert(venue.counters().refused_by_adapter == 0);
        // An opening order over the quantity cap (11 > 10, notional 10 USD) is refused and counted.
        venue.send_order(make_order(82, exchange::Side::Buy, 1.0, 11));
        assert(wire.frames.size() == 2);
        assert(venue.counters().orders_sent == 2);
        assert(venue.counters().refused_by_adapter == 1);
        assert(venue.rejected_orders() == 1);
        // An opening order inside the quantity cap but over the notional cap (10 x 20 = 200 USD > 100) is refused too.
        venue.send_order(make_order(83, exchange::Side::Buy, 20.0, 10));
        assert(wire.frames.size() == 2);
        assert(venue.counters().orders_sent == 2);
        assert(venue.counters().refused_by_adapter == 2);
        assert(venue.rejected_orders() == 2);
        // The boundary is inclusive, and a size refusal does not spend the session budget or set its latch.
        venue.send_order(make_order(84, exchange::Side::Buy, 10.0, 10));
        assert(wire.frames.size() == 3);
        assert(venue.counters().orders_sent == 3);
        assert(venue.counters().refused_by_adapter == 2);
        assert(venue.counters().cap_refused == 0);
        assert(!venue.session_cap_reached());
    }

    // Round 4 UP 8x N3440 wall audit (2026-12-30): the $50/order adapter wall is an opening-order bound. At the
    // 0.02468 mark one UP contract is 10 UP = $0.2468, so the 8x ladder's opening clip (139 ct) is $34.31 (inside
    // $50, allowed), while its inventory close (1950 ct peak = $481.26; 1672 ct L0 = $412.66) is far above $50.
    // A reduce-only close must reach the wire; the same size as an opening order must be refused by the wall.
    {
        RecordingTransport wire;
        LiveVenue venue(wire, LiveVenueConfig{.max_order_notional_usd = 50.0, .quantity_scale = 1000000});
        // UP engine units: 1 contract = 10 UP * quantity_scale; notional = price * contracts * 10.
        const uint64_t up_clip = 139ULL * 10ULL * 1000000ULL;    // 139 ct = $34.31
        const uint64_t up_l0 = 1672ULL * 10ULL * 1000000ULL;     // 1672 ct = $412.66
        const uint64_t up_peak = 1950ULL * 10ULL * 1000000ULL;   // 1950 ct = $481.26
        // Opening clip: inside the wall -> sent.
        venue.send_order(make_order(90, exchange::Side::Buy, 0.02468, up_clip));
        assert(wire.frames.size() == 1);
        assert(wire.frames.back() == "ORDER 90 BTC-PERPETUAL B 0.02468 1390000000 Gtc");
        // Opening inventory-sized order: over the wall -> refused before the wire.
        venue.send_order(make_order(91, exchange::Side::Buy, 0.02468, up_l0));
        assert(wire.frames.size() == 1);
        assert(venue.counters().refused_by_adapter == 1);
        assert(venue.rejected_orders() == 1);
        // Reduce-only closes of both the L0 and the peak inventory: exempt from the $50 wall -> sent as CLOSE.
        exchange::Order close_l0 = make_order(92, exchange::Side::Sell, 0.02468, up_l0);
        close_l0.reduce_only = true;
        venue.send_order(close_l0);
        exchange::Order close_peak = make_order(93, exchange::Side::Sell, 0.02468, up_peak);
        close_peak.reduce_only = true;
        venue.send_order(close_peak);
        assert(wire.frames.size() == 3);
        assert(wire.frames[1] == "CLOSE 92 BTC-PERPETUAL S 16720000000");
        assert(wire.frames[2] == "CLOSE 93 BTC-PERPETUAL S 19500000000");
        assert(venue.counters().orders_sent == 3);
        assert(venue.counters().refused_by_adapter == 1);
    }

    // A wire that refuses is counted as a failure and not as a sent order. An adapter that reported success on
    // a dead wire would make the next reconciliation the first evidence that anything was wrong.
    {
        RecordingTransport wire;
        LiveVenue venue(wire);
        wire.fail_next = true;
        venue.send_order(make_order(1, exchange::Side::Buy, 10.0, 1));
        assert(wire.frames.empty());
        assert(venue.counters().orders_sent == 0);
        assert(venue.counters().transport_failures == 1);
        assert(venue.counters().refused_by_adapter == 1);
    }

    // A refusal is told to the caller as well as counted. The pipeline compares `rejected_orders` across a
    // submission to tell a refused order from a working one, so an adapter that only incremented its own counter left
    // the strategy quoting against orders the venue never saw: the demo's 60 s session refused 37 of its 58 orders at
    // the cap, then sent the venue a cancel for every one of them.
    {
        RecordingTransport wire;
        LiveVenue venue(wire, LiveVenueConfig{.max_orders = 1});
        venue.send_order(make_order(60, exchange::Side::Buy, 10.0, 1));
        assert(venue.rejected_orders() == 0);
        venue.send_order(make_order(61, exchange::Side::Buy, 10.0, 1));
        assert(wire.frames.size() == 1);
        assert(venue.rejected_orders() == 1);
        // A dead wire refuses too: the order did not reach the venue either way.
        wire.fail_next = true;
        venue.send_order(make_order(62, exchange::Side::Buy, 10.0, 1));
        assert(venue.rejected_orders() == 2);
        assert(venue.counters().refused_by_adapter == 2);
    }

    // The rate bound, which is the shape of the risk a maker carries: the session cap bounds a whole run, so a
    // strategy that replaces its quotes meets it in seconds and is refused for the rest of the session -- 383 quotes
    // against a 20-order cap in one 60 s demo run. The window is one second, read from the adapter's own clock so the
    // bound is measurable rather than timing-dependent, and a close is exempt from it as it is from the session cap.
    {
        RecordingTransport wire;
        LiveVenue venue(wire, LiveVenueConfig{.max_orders_per_second = 2});
        assert(venue.max_orders_per_second() == 2);
        uint64_t now_us = 1'000'000;
        venue.set_order_clock([&now_us] { return now_us; });
        venue.send_order(make_order(70, exchange::Side::Buy, 10.0, 1));
        venue.send_order(make_order(71, exchange::Side::Buy, 10.0, 1));
        assert(wire.frames.size() == 2);
        assert(venue.rejected_orders() == 0);
        venue.send_order(make_order(72, exchange::Side::Buy, 10.0, 1));
        assert(wire.frames.size() == 2);
        assert(venue.counters().rate_limited == 1);
        assert(venue.rejected_orders() == 1);
        // A second later the window has moved on and the next order goes out.
        now_us += 1'000'000;
        venue.send_order(make_order(73, exchange::Side::Buy, 10.0, 1));
        assert(wire.frames.size() == 3);
        assert(venue.counters().rate_limited == 1);
        // A close is the one order the bound must not throttle.
        exchange::Order close = make_order(74, exchange::Side::Sell, 10.0, 1);
        close.reduce_only = true;
        venue.send_order(close);
        assert(wire.frames.size() == 4);
        assert(venue.counters().rate_limited == 1);
        assert(venue.rejected_orders() == 1);
    }

    // The rate counter travels from the adapter into the heartbeat/runtime shape the daily report reads on a scheduled
    // ACTIVE->STANDBY close: cumulative `venue_rate_limited`, the per-beat delta, the adapter window
    // (`venue_orders_per_second`) and the local risk levers (`risk_orders_per_second`/`risk_order_burst`). Admission is
    // unchanged: a close is still exempt and accepted orders still reach the wire exactly as before.
    {
        RecordingTransport wire;
        LiveVenue venue(wire, LiveVenueConfig{.max_orders_per_second = 2});
        uint64_t now_us = 1'000'000;
        venue.set_order_clock([&now_us] { return now_us; });
        venue.send_order(make_order(80, exchange::Side::Buy, 10.0, 1));
        venue.send_order(make_order(81, exchange::Side::Buy, 10.0, 1));
        venue.send_order(make_order(82, exchange::Side::Buy, 10.0, 1));
        assert(wire.frames.size() == 2);
        assert(venue.counters().rate_limited == 1);
        assert(venue.rejected_orders() == 1);
        assert(venue.max_orders_per_second() == 2);
        // The session copies these three facts from the adapter and the run config; the shape is pinned here, and the
        // per-beat delta is the same reset-safe difference the session computes (`refused_delta`'s shape).
        HeartbeatTick tick;
        tick.venue_rate_limited = venue.counters().rate_limited;
        tick.venue_rate_limited_delta = venue.counters().rate_limited;
        tick.venue_orders_per_second = venue.max_orders_per_second();
        tick.risk_orders_per_second = 20.0;
        tick.risk_order_burst = 4;
        assert(format_heartbeat(tick, 60'000).find(
                   "venue_rate_limited=1 venue_rate_limited_delta=1 venue_orders_per_second=2 "
                   "risk_orders_per_second=20 risk_order_burst=4") != std::string::npos);
        RuntimeState state;
        state.venue_rate_limited = venue.counters().rate_limited;
        state.venue_rate_limited_delta = tick.venue_rate_limited_delta;
        state.venue_orders_per_second = venue.max_orders_per_second();
        state.risk_orders_per_second = tick.risk_orders_per_second;
        state.risk_order_burst = tick.risk_order_burst;
        const std::string json = runtime_state_json(state);
        assert(json.find("\"venue_rate_limited\":1") != std::string::npos);
        assert(json.find("\"venue_rate_limited_delta\":1") != std::string::npos);
        assert(json.find("\"venue_orders_per_second\":2") != std::string::npos);
        assert(json.find("\"risk_orders_per_second\":20") != std::string::npos);
        assert(json.find("\"risk_order_burst\":4") != std::string::npos);
        // A close is still exempt and adds no rate refusal; another opening order in the same second is refused and
        // moves the counter from 1 to 2 -- monotonic per process, and the admission path is untouched.
        exchange::Order close = make_order(83, exchange::Side::Sell, 10.0, 1);
        close.reduce_only = true;
        venue.send_order(close);
        assert(wire.frames.size() == 3);
        assert(venue.counters().rate_limited == 1);
        venue.send_order(make_order(84, exchange::Side::Buy, 10.0, 1));
        assert(wire.frames.size() == 3);
        assert(venue.counters().rate_limited == 2);
    }

    // The four replies a venue can send, mapped onto the reports the pipeline already consumes.
    {
        RecordingTransport wire;
        LiveVenue venue(wire);
        std::vector<ExecutionReport> reports;
        venue.set_report_callback([&reports](const ExecutionReport& report) { reports.push_back(report); });

        // The relay's replies carry the id and nothing else, so the adapter's table has to hold the orders they are
        // about: a fill for an order it never sent is dropped (there is no side to book it in), and this block is the
        // four replies' mapping, so the two orders are sent first.
        venue.send_order(make_order(7, exchange::Side::Buy, 6421.5, 10));
        venue.send_order(make_order(9, exchange::Side::Buy, 6421.5, 10));
        assert(venue.on_frame("ACK 7 10"));  // accepted and working, ten units still resting
        assert(venue.on_frame("FILL 7 6421.5 4"));
        assert(venue.on_frame("CANCELED 7 user"));
        assert(venue.on_frame("REJECT 9 venue:51006"));
        assert(reports.size() == 4);

        // An acknowledgement is a resting order carrying what is left, not a fill.
        assert(reports[0].order_id == 7 && reports[0].exec_type == ExecType::Resting);
        assert(reports[0].quantity == 10 && reports[0].executed_quantity() == 0);

        // A fill is a trade: its quantity is the fill, not the remainder, and its price is the one that traded.
        assert(reports[1].exec_type == ExecType::Trade);
        assert(reports[1].price == 6421.5 && reports[1].quantity == 4);
        assert(reports[1].executed_quantity() == 4 && reports[1].remaining_quantity() == 0);

        // A cancel carries who asked for it, because a user cancel may be re-quoted at once and a venue cancel
        // deserves the same backoff as a rejection.
        assert(reports[2].exec_type == ExecType::Cancelled);
        assert(reports[2].cancel_reason == CancelReason::User);

        // A refusal is the venue's, which is what distinguishes it from a pre-trade control's refusal -- and the
        // venue's own sub-code is carried beside the class, because `51006` is the answer the record needs.
        assert(reports[3].exec_type == ExecType::Rejected);
        assert(reports[3].reject_reason == RejectReason::Venue);
        assert(reports[3].reject_detail == "51006");
        // A frame from an older relay names the class alone and still parses, with no detail invented. A fresh id,
        // because a second ending for an ended order is the duplicate the adapter drops.
        venue.send_order(make_order(11, exchange::Side::Buy, 6421.5, 10));
        assert(venue.on_frame("REJECT 11 venue"));
        assert(reports.size() == 5);
        assert(reports.back().reject_reason == RejectReason::Venue && reports.back().reject_detail.empty());
        assert(venue.counters().reports_decoded == 5);
        assert(venue.counters().frames_dropped == 0);
    }

    // A frame the decoder does not understand is counted and reported as unhandled, not swallowed: a venue that
    // adds a field must not look like a venue that said nothing.
    {
        RecordingTransport wire;
        LiveVenue venue(wire);
        std::vector<ExecutionReport> reports;
        venue.set_report_callback([&reports](const ExecutionReport& report) { reports.push_back(report); });

        assert(!venue.on_frame("HEARTBEAT 12"));
        assert(!venue.on_frame("FILL 7 6421.5"));
        assert(!venue.on_frame("ACK not-a-number 10"));
        assert(reports.empty());
        assert(venue.counters().frames_dropped == 3);
    }

    // The two calls the in-process engine uses to simulate a market are no-ops here, and the counters say so:
    // a live venue matches its own orders, so a book update cannot fill anything.
    {
        RecordingTransport wire;
        LiveVenue venue(wire);
        BboQuote quote{};
        MarketTrade trade{};
        venue.process_bbo(quote);
        venue.process_market_trade(trade);
        assert(wire.frames.empty());
        assert(venue.counters().orders_sent == 0);
        assert(venue.counters().reports_decoded == 0);
    }

    // A report carries the owner its order was sent with, and only while the order lives. The pipeline books a
    // fill against its own owner and ignores every other, so an adapter that dropped the field reported every fill
    // and accounted for none of them -- which is exactly what the first app-level run did.
    {
        RecordingTransport wire;
        LiveVenue venue(wire);
        std::vector<ExecutionReport> reports;
        venue.set_report_callback([&reports](const ExecutionReport& report) { reports.push_back(report); });

        exchange::Order order = make_order(11, exchange::Side::Buy, 10.0, 5);
        order.owner = "MarketMaker";
        venue.send_order(order);

        assert(venue.on_frame("FILL 11 10 5"));
        // The fill, then the ending: the order was five units and the fill was all of it. The owner, the symbol, the
        // side and the role are the sent order's, not the frame's -- an adapter that dropped the owner booked no fill
        // at all, which is what the first app-level run did.
        assert(reports.size() == 2);
        assert(reports[0].owner == "MarketMaker");
        // The symbol is the position's key: a report without it books the fill under the empty string, where no mid
        // is ever found, and the account reports its cash as equity while the position is worth nothing.
        assert(reports[0].symbol == "BTC-PERPETUAL");
        assert(reports[0].side == exchange::Side::Buy && reports[0].liquidity_role == LiquidityRole::Maker);
        assert(reports[1].exec_type == ExecType::Filled);
        // The entry survives the ending: the venue fills what it can at the moment it cancels the remainder, and that
        // report still belongs to this order -- its owner, side and symbol are the order's, not the report's defaults.
        // A cancel after the ending is a duplicate, so the late fill is the third report rather than the second.
        assert(venue.on_frame("CANCELED 11 user"));
        assert(reports.size() == 2);
        assert(venue.counters().duplicate_reports == 1);
        assert(venue.on_frame("FILL 11 10 1"));
        assert(reports.size() == 3 && reports[2].owner == "MarketMaker");
        assert(reports[2].side == exchange::Side::Buy && reports[2].exec_type == ExecType::Trade);

        // A sell order's fill is a sell, and an immediate order's fill is a taker: both come from the sent order,
        // because the frame carries neither and the report's defaults are the wrong answer for both.
        exchange::Order sell = make_order(12, exchange::Side::Sell, 10.0, 4, TimeInForce::Ioc);
        sell.owner = "MarketMaker";
        venue.send_order(sell);
        assert(venue.on_frame("FILL 12 10 4"));
        assert(reports.size() == 5);
        assert(reports[3].side == exchange::Side::Sell && reports[3].liquidity_role == LiquidityRole::Taker);
        assert(reports[4].exec_type == ExecType::Filled);
    }

    // A report's timestamp is the market clock the run was on when it heard the answer, and without a clock it
    // stays zero. The stamp is what makes a session recorded through this adapter replayable: `RecordedVenue`
    // releases each answer once the replay's clock passes its timestamp, so zero means "every answer at the
    // first event", which is not the session that happened.
    {
        RecordingTransport wire;
        LiveVenue venue(wire);
        std::vector<ExecutionReport> reports;
        venue.set_report_callback([&reports](const ExecutionReport& report) { reports.push_back(report); });
        assert(venue.on_frame("ACK 7 10"));
        assert(reports.size() == 1 && reports[0].ts == 0);
    }
    {
        RecordingTransport wire;
        LiveVenue venue(wire);
        std::vector<ExecutionReport> reports;
        venue.set_report_callback([&reports](const ExecutionReport& report) { reports.push_back(report); });
        uint64_t market_time = 1585699220749000;
        venue.set_report_clock([&market_time] { return market_time; });
        assert(venue.on_frame("ACK 7 10"));
        market_time += 9000;  // the next event, nine microseconds of market later
        assert(venue.on_frame("CANCELED 7 user"));
        assert(reports.size() == 2);
        assert(reports[0].ts == 1585699220749000);
        assert(reports[1].ts == 1585699220758000);
    }

    // The venue's own fee rides on a fill's frame when it reports one, and a frame without it leaves the report at
    // zero: this adapter charges nothing of its own, because a fee it invented would be a number the venue never
    // billed. A fee field the parser cannot read drops the frame rather than booking a zero.
    {
        RecordingTransport wire;
        LiveVenue venue(wire);
        std::vector<ExecutionReport> reports;
        venue.set_report_callback([&reports](const ExecutionReport& report) { reports.push_back(report); });
        venue.send_order(make_order(7, exchange::Side::Buy, 6421.5, 4));
        venue.send_order(make_order(8, exchange::Side::Buy, 6421.5, 4));
        venue.send_order(make_order(9, exchange::Side::Buy, 6421.5, 4));
        venue.send_order(make_order(10, exchange::Side::Buy, 6421.5, 4));
        assert(venue.on_frame("FILL 7 6421.5 4 0.02"));
        assert(venue.on_frame("FILL 8 6421.5 4 -0.01"));
        assert(venue.on_frame("FILL 9 6421.5 4"));
        // Three fills and three endings: each order was four units and its fill completed it.
        assert(reports.size() == 6);
        assert(reports[0].fee == 0.02);
        assert(reports[2].fee == -0.01);
        assert(reports[4].fee == 0.0);
        assert(reports[1].exec_type == ExecType::Filled && reports[3].exec_type == ExecType::Filled &&
               reports[5].exec_type == ExecType::Filled);
        assert(!venue.on_frame("FILL 10 6421.5 4 not-a-fee"));
        assert(venue.counters().frames_dropped == 1);
    }

    // The venue's own role beats the adapter's rule: a frame with a sixth field books the fill in the role the venue
    // charged, which is the difference between a resting quote and the taker fill a stale price turned it into. A
    // role the parser does not know drops the frame rather than picking a rate for it.
    {
        RecordingTransport wire;
        LiveVenue venue(wire);
        std::vector<ExecutionReport> reports;
        venue.set_report_callback([&reports](const ExecutionReport& report) { reports.push_back(report); });
        venue.send_order(make_order(30, exchange::Side::Buy, 6421.5, 4));
        venue.send_order(make_order(31, exchange::Side::Buy, 6421.5, 4));
        assert(venue.on_frame("FILL 30 6421.5 4 0.02 taker"));
        assert(venue.on_frame("FILL 31 6421.5 4 0.01 maker"));
        assert(reports[0].liquidity_role == LiquidityRole::Taker);
        assert(reports[2].liquidity_role == LiquidityRole::Maker);
        // Without the field the rule stands: these were sent Gtc, so the adapter books them as maker.
        venue.send_order(make_order(32, exchange::Side::Buy, 6421.5, 4));
        assert(venue.on_frame("FILL 32 6421.5 4 0.01"));
        assert(reports[4].liquidity_role == LiquidityRole::Maker);
        venue.send_order(make_order(33, exchange::Side::Buy, 6421.5, 4));
        assert(!venue.on_frame("FILL 33 6421.5 4 0.01 sometimes"));
        assert(venue.counters().frames_dropped == 1);
    }

    // A fill can arrive after the cancel that raced it: the venue fills what it can at the moment it cancels the
    // remainder, and that report still has to be booked in the order's own side. The entry is kept through the
    // cancel for exactly this, and a fill for an order the adapter never sent is dropped rather than booked with the
    // report's defaults -- which is how a short venue position was booked as a long one.
    {
        RecordingTransport wire;
        LiveVenue venue(wire);
        std::vector<ExecutionReport> reports;
        venue.set_report_callback([&reports](const ExecutionReport& report) { reports.push_back(report); });
        venue.send_order(make_order(40, exchange::Side::Sell, 6421.5, 10));
        assert(venue.on_frame("CANCELED 40 user"));
        assert(venue.on_frame("FILL 40 6421.5 10"));
        // A cancel the venue refuses because the order filled (`51400`) arrives as `REJECT`, and the fill follows it:
        // the entry survives that too, or the fill is dropped and the position misses what the venue executed.
        venue.send_order(make_order(42, exchange::Side::Buy, 6421.5, 10));
        assert(venue.on_frame("REJECT 42 venue"));
        assert(venue.on_frame("FILL 42 6421.5 10"));
        assert(reports.size() == 4);
        assert(reports[1].exec_type == ExecType::Trade);
        assert(reports[1].side == exchange::Side::Sell);
        assert(reports[1].symbol == "BTC-PERPETUAL");
        assert(reports[3].exec_type == ExecType::Trade);
        assert(reports[3].side == exchange::Side::Buy);
        assert(!venue.on_frame("FILL 41 6421.5 10"));
        assert(venue.counters().frames_dropped == 1);
    }

    // One ending, reported twice. The relay answers a cancel on its REST path and the venue reports the same
    // cancellation on the private `orders` channel, so the adapter received two terminal frames for one order: the
    // ledger counted the second as a report for an order it had already closed (13 of them in one 60 s demo session)
    // and released the order's pending quantity a second time. The first ending is forwarded, the second is dropped
    // and counted, and a fill after the ending is still forwarded -- that is the order's quantity, not another end.
    {
        RecordingTransport wire;
        LiveVenue venue(wire);
        std::vector<ExecutionReport> reports;
        venue.set_report_callback([&reports](const ExecutionReport& report) { reports.push_back(report); });
        venue.send_order(make_order(50, exchange::Side::Sell, 6421.5, 10));
        assert(venue.on_frame("CANCELED 50 user"));
        assert(venue.on_frame("CANCELED 50 venue"));
        assert(reports.size() == 1);
        assert(venue.counters().duplicate_reports == 1);
        assert(venue.on_frame("FILL 50 6421.5 10"));
        assert(reports.size() == 2 && reports[1].exec_type == ExecType::Trade);
        assert(venue.counters().duplicate_reports == 1);

        // A terminal report for an id this adapter never sent is still forwarded: the pipeline is what has to say
        // it could not attribute it, and the adapter has no order to compare it with.
        assert(venue.on_frame("CANCELED 51 user"));
        assert(reports.size() == 3);
        assert(venue.counters().duplicate_reports == 1);
    }

    // A fill that completes the order ends it, because neither relay maps the venue's `state: filled` to a line: every
    // live run read `audited_filled_orders=0`, and the only thing that closed a filled order was a cancel the venue
    // refused. The adapter knows the size it sent, so the fills reaching it is the fact -- the fill first, then the
    // ending, so the account has the quantity before the audit closes.
    {
        RecordingTransport wire;
        LiveVenue venue(wire);
        std::vector<ExecutionReport> reports;
        venue.set_report_callback([&reports](const ExecutionReport& report) { reports.push_back(report); });
        venue.send_order(make_order(80, exchange::Side::Buy, 10.0, 10));
        assert(venue.on_frame("FILL 80 10 4"));
        assert(reports.size() == 1 && reports[0].exec_type == ExecType::Trade);
        assert(venue.on_frame("FILL 80 10 6"));
        assert(reports.size() == 3);
        assert(reports[1].exec_type == ExecType::Trade);
        assert(reports[2].exec_type == ExecType::Filled);
        // A `Filled` report carries the order's remaining quantity, which is none, so the account books nothing twice.
        assert(reports[2].quantity == 0 && reports[2].executed_quantity() == 0);
        assert(reports[2].side == exchange::Side::Buy && reports[2].symbol == "BTC-PERPETUAL");
        // The ending is reported once: the venue's answer to a later cancel is a duplicate, not a second end.
        assert(venue.on_frame("REJECT 80 venue"));
        assert(reports.size() == 3);
        assert(venue.counters().duplicate_reports == 1);
        // A fill the venue rounds past the size sent is clamped, and a fill after the end is still forwarded -- that
        // is the order's quantity, not another ending.
        venue.send_order(make_order(81, exchange::Side::Sell, 10.0, 10));
        assert(venue.on_frame("FILL 81 10 12"));
        assert(reports.size() == 5 && reports[4].exec_type == ExecType::Filled);
        assert(venue.on_frame("FILL 81 10 2"));
        assert(reports.size() == 6 && reports[5].exec_type == ExecType::Trade);
        // A fill that does not complete the order leaves it open, and the cancel that ends it still does.
        venue.send_order(make_order(82, exchange::Side::Buy, 10.0, 10));
        assert(venue.on_frame("FILL 82 10 4"));
        assert(venue.on_frame("CANCELED 82 user"));
        assert(reports.size() == 8 && reports[7].exec_type == ExecType::Cancelled);
    }

    // The venue's own working-order set: `PENDING` replaces it, an acknowledgement adds to it, a cancel marks it stale
    // and an end-of-order removes one. `query_order` reads that set, and the second query after a cancel is a question
    // about the venue now -- which is what `[RESUME]`'s `cancelled` count needs on a live venue.
    {
        RecordingTransport wire;
        LiveVenue venue(wire, LiveVenueConfig{.query_timeout_ms = 0});
        // No snapshot yet: nobody has asked the venue, so the answer is that it has not said -- not that the order is
        // gone. Asking does not go to the wire either; a caller may be inside the gateway's own walk over its table.
        assert(venue.query_order(7) == OrderQuery::Unanswered);
        assert(wire.frames.empty());
        assert(venue.on_frame("PENDING 2 7 9"));
        assert(venue.counters().pending_answers == 1);
        assert(venue.query_order(7) == OrderQuery::Working);
        assert(venue.query_order(8) == OrderQuery::Unknown);
        // A cancel changes the set at the venue, and only a new query can confirm it: until then the last complete
        // list is what `query_order` has.
        venue.cancel_order(7);
        assert(wire.frames.back() == "CANCEL 7");
        assert(venue.query_order(7) == OrderQuery::Working);
        venue.settle_queries();
        assert(wire.frames.back() == "PENDING");
        assert(venue.on_frame("PENDING 1 9"));
        // The venue's own end-of-order removes it without waiting for a query.
        assert(venue.on_frame("CANCELED 7 user"));
        assert(venue.on_frame("PENDING 1 9"));
        assert(venue.query_order(7) == OrderQuery::Unknown);
        assert(venue.query_order(9) == OrderQuery::Working);
    }

    // An answer that cannot be given is not an empty set, and a malformed query answer is dropped rather than read as
    // one: `PENDING unavailable` leaves the previous list in place and marks it stale -- and the staleness is what
    // `query_order` reports, so a recovery refuses to start instead of counting every inherited order as gone.
    {
        RecordingTransport wire;
        LiveVenue venue(wire, LiveVenueConfig{.query_timeout_ms = 0});
        assert(venue.on_frame("PENDING 1 7"));
        assert(venue.query_order(7) == OrderQuery::Working);
        assert(venue.on_frame("PENDING unavailable"));
        assert(venue.query_order(7) == OrderQuery::Unanswered);
        // A complete list is what clears it, and only a list: the dropped frames below are not answers.
        assert(!venue.on_frame("PENDING 3 7"));
        assert(!venue.on_frame("PENDING 1 not-a-number"));
        assert(venue.query_order(7) == OrderQuery::Unanswered);
        assert(venue.counters().frames_dropped == 2);
        assert(venue.on_frame("PENDING 1 7"));
        assert(venue.query_order(7) == OrderQuery::Working);
        assert(venue.on_frame("EQUITY unavailable"));
        assert(!venue.venue_equity_usd().has_value());
        assert(venue.on_frame("EQUITY 998.5"));
        assert(venue.venue_equity_usd().has_value() && *venue.venue_equity_usd() == 998.5);
        assert(venue.counters().equity_answers == 1);
        // The position answer is signed, because a short is the ledger's negative quantity, and `unavailable` clears it
        // rather than leaving an older reading in place. The four-field shape states what the number is counted in --
        // engine units per coin and the coin -- which is what lets the reconciliation refuse a comparison across two
        // conventions; the two-field shape is an older relay and leaves the unit unstated rather than assumed.
        assert(venue.on_frame("POSITION -900"));
        assert(venue.venue_position().has_value() && *venue.venue_position() == -900);
        assert(!venue.venue_units_per_coin() && venue.venue_coin().empty());
        assert(venue.counters().position_answers == 1);
        assert(venue.on_frame("POSITION 10000 1000000 BTC"));
        assert(venue.venue_position().has_value() && *venue.venue_position() == 10000);
        assert(venue.venue_units_per_coin() == 1000000 && venue.venue_coin() == "BTC");
        assert(venue.counters().position_answers == 2);
        // A stated unit has to be usable: zero units per coin, or no coin, is dropped rather than believed.
        assert(!venue.on_frame("POSITION 10000 0 BTC"));
        assert(!venue.on_frame("POSITION 10000 1000000"));
        assert(!venue.on_frame("POSITION 10000 1000000 BTC extra"));
        assert(venue.counters().frames_dropped == 5);
        assert(venue.on_frame("POSITION unavailable"));
        assert(!venue.venue_position().has_value());
        assert(!venue.venue_units_per_coin() && venue.venue_coin().empty());
        assert(!venue.on_frame("POSITION not-a-number"));
        assert(venue.counters().frames_dropped == 6);
        // The balance and position answers are order-less frames: they must not become reports about an order.
        assert(venue.counters().reports_decoded == 0);
    }

    // Phase 3 (stateless Exchange-SSOT start): `PENDING_INST` and `POSITION_FULL` are pure additions. The old
    // `PENDING`/`POSITION` answers keep their exact old state and counters; the new frames never overwrite them, and
    // the new state starts unavailable so an adopted start cannot read "nobody said" as "none working".
    {
        RecordingTransport wire;
        LiveVenue venue(wire, LiveVenueConfig{.query_timeout_ms = 0});
        assert(!venue.pending_inst_ids().has_value());
        assert(!venue.venue_position_full().has_value());
        // The old account-wide list and the new instrument-scoped list are separate questions with separate answers.
        assert(venue.on_frame("PENDING 2 7 9"));
        assert(!venue.pending_inst_ids().has_value());
        assert(venue.on_frame("PENDING_INST 1 9"));
        assert(venue.pending_inst_ids().has_value());
        assert((*venue.pending_inst_ids() == std::vector<uint64_t>{9}));
        assert(venue.pending_inst_ids()->size() == 1);
        assert(venue.query_order(7) == OrderQuery::Working);  // the old list is untouched by the new answer
        assert(venue.on_frame("PENDING 0"));
        assert(venue.query_order(7) == OrderQuery::Unknown);
        assert((*venue.pending_inst_ids() == std::vector<uint64_t>{9}));  // and the new list by the old answer
        assert(venue.counters().pending_inst_answers == 1);
        assert(venue.counters().pending_answers == 2);
        // The ids come back sorted so a cancel loop is deterministic whatever order the venue listed them.
        assert(venue.on_frame("PENDING_INST 3 12 7 9"));
        assert((*venue.pending_inst_ids() == std::vector<uint64_t>{7, 9, 12}));
        assert(venue.counters().pending_inst_answers == 2);
        // A malformed list is dropped, never read as empty or partial.
        assert(!venue.on_frame("PENDING_INST 2 7"));
        assert(!venue.on_frame("PENDING_INST 1 not-a-number"));
        assert(!venue.on_frame("PENDING_INST"));
        assert(venue.counters().frames_dropped == 3);
        assert((*venue.pending_inst_ids() == std::vector<uint64_t>{7, 9, 12}));
        // `unavailable` marks the instrument list stale and clears no old-answer state: `pending_inst_ids` is nullopt
        // and the generation moved, so a wait stops and a caller cannot read the previous list as this instrument's.
        assert(venue.on_frame("PENDING_INST unavailable"));
        assert(!venue.pending_inst_ids().has_value());
        assert(venue.counters().pending_inst_answers == 2);  // an unavailable answer is not a list answer
    }
    {
        RecordingTransport wire;
        LiveVenue venue(wire, LiveVenueConfig{.query_timeout_ms = 0});
        // `POSITION_FULL` carries the old number+convention plus the venue's mark and average entry. Five fields when
        // the venue reports no average; the mark is required and must be positive.
        assert(venue.on_frame("POSITION_FULL -900 1000000 BTC 6421.5 6400"));
        auto full = venue.venue_position_full();
        assert(full.has_value());
        assert(full->units == -900 && full->units_per_coin == 1000000 && full->coin == "BTC");
        assert(full->mark_px == 6421.5 && full->avg_px == 6400.0);
        assert(venue.counters().position_full_answers == 1);
        // The old position snapshot is a separate question: the new answer does not touch `venue_position`.
        assert(!venue.venue_position().has_value());
        assert(venue.on_frame("POSITION 10000 1000000 BTC"));
        assert(venue.venue_position().has_value() && *venue.venue_position() == 10000);
        assert(venue.venue_position_full()->units == -900);  // and the old answer does not touch the full snapshot
        // Five fields: no average entry; the audit average reads 0.
        assert(venue.on_frame("POSITION_FULL 0 1000000 BTC 101.25"));
        full = venue.venue_position_full();
        assert(full.has_value() && full->units == 0 && full->mark_px == 101.25 && full->avg_px == 0.0);
        assert(venue.counters().position_full_answers == 2);
        // Missing/zero mark, zero units-per-coin, no coin, wrong arity and non-numeric fields are dropped -- never
        // read as a mark of zero, which would make an adopted bound meaningless.
        assert(!venue.on_frame("POSITION_FULL 10 1000000 BTC 0 6400"));
        assert(!venue.on_frame("POSITION_FULL 10 1000000 BTC"));
        assert(!venue.on_frame("POSITION_FULL 10 0 BTC 100 99"));
        assert(!venue.on_frame("POSITION_FULL 10 1000000  100 99"));
        assert(!venue.on_frame("POSITION_FULL 10 1000000 BTC 100 99 extra"));
        assert(!venue.on_frame("POSITION_FULL x 1000000 BTC 100 99"));
        assert(!venue.on_frame("POSITION_FULL 10 1000000 BTC nan 99"));
        assert(!venue.on_frame("POSITION_FULL 10 1000000 BTC 100 -1"));
        assert(venue.counters().frames_dropped == 8);
        // The last valid answer stands until a newer one or an `unavailable`.
        assert(venue.venue_position_full()->units == 0);
        assert(venue.on_frame("POSITION_FULL unavailable"));
        assert(!venue.venue_position_full().has_value());
        // `POSITION_FULL unavailable` does not clear the old `POSITION` snapshot; the frames are independent.
        assert(venue.venue_position().has_value() && *venue.venue_position() == 10000);
        assert(venue.counters().position_full_answers == 2);
    }
    // The two new queries on the wire: each sends its own frame and waits for its own answer. A lost `PENDING_INST`
    // or `POSITION_FULL` request is retried inside the budget like the old reads; an `unavailable` answer is not.
    {
        RecordingTransport wire;
        LiveVenue venue(wire, LiveVenueConfig{.query_timeout_ms = 40});
        bool answer_unavailable = false;
        venue.set_query_pump([&venue, &wire, &answer_unavailable]
        {
            if (answer_unavailable)
            {
                if (wire.frames.back() == "PENDING_INST") venue.on_frame("PENDING_INST unavailable");
                if (wire.frames.back() == "POSITION_FULL") venue.on_frame("POSITION_FULL unavailable");
                return;
            }
            if (!venue.pending_inst_ids().has_value() && wire.frames.back() == "PENDING_INST")
                venue.on_frame("PENDING_INST 2 7 9");
            if (!venue.venue_position_full().has_value() && wire.frames.back() == "POSITION_FULL")
                venue.on_frame("POSITION_FULL 25000 1000000 BTC 100.5 99.25");
        });
        assert(venue.refresh_pending_inst());
        assert(wire.frames.back() == "PENDING_INST");
        assert((*venue.pending_inst_ids() == std::vector<uint64_t>{7, 9}));
        assert(venue.refresh_position_full());
        assert(wire.frames.back() == "POSITION_FULL");
        assert(venue.venue_position_full()->units == 25000 &&
               venue.venue_position_full()->mark_px == 100.5 &&
               venue.venue_position_full()->avg_px == 99.25);
        assert(venue.counters().pending_inst_queries == 1 && venue.counters().pending_inst_failures == 0);
        assert(venue.counters().position_full_queries == 1 && venue.counters().position_full_failures == 0);
        // An `unavailable` answer is the venue's word: the call fails at once and the wait does not become a timeout.
        answer_unavailable = true;
        assert(!venue.refresh_pending_inst());
        assert(!venue.pending_inst_ids().has_value());
        assert(!venue.refresh_position_full());
        assert(!venue.venue_position_full().has_value());
        assert(venue.counters().pending_inst_failures == 1 && venue.counters().position_full_failures == 1);
    }

    // A lost equity request is retried inside the budget: a run asks at the start and at the end, and the end's one
    // answer is the whole comparison, so a single send is not enough evidence that the venue cannot answer. An answer
    // that says `unavailable` is not retried -- that one is the venue's word, not a lost frame.
    {
        RecordingTransport wire;
        LiveVenue venue(wire, LiveVenueConfig{.query_timeout_ms = 40});
        venue.set_query_pump([&venue, &wire]
        {
            if (wire.frames.size() < 2 || venue.venue_equity_usd().has_value()) return;
            venue.on_frame("EQUITY 998.5");
        });
        assert(venue.refresh_equity());
        assert(venue.venue_equity_usd().has_value() && *venue.venue_equity_usd() == 998.5);
        assert(wire.frames.size() == 2);
        assert(wire.frames[0] == "EQUITY" && wire.frames[1] == "EQUITY");
        assert(venue.counters().equity_queries == 1);
        assert(venue.counters().equity_failures == 0);
    }

    return 0;
}
