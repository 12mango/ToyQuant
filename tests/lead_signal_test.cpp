// V2 Fair Price Module 1: unit tests for the cross-venue lead signal and the blended fair price.
//
// Pins the properties the replay arms rely on:
//   * P_fair = (1 - w_ext) * P_OKX + w_ext * P_ext_lead; w_ext = 0 (and mode off) return P_OKX exactly;
//   * no look-ahead: a tape row takes effect only at ts + offset + rtt, on the OKX/engine clock;
//   * directional freeze: an upward move freezes the asks, a downward move the bids, for cooldown_ms after the
//     effective time; a new trigger extends a freeze, never shortens it;
//   * staleness: an external mid older than max_age_ms falls back to P_OKX;
//   * the tape reader accepts the aligned 12-column format (and an 11-column one), filters by symbol, ignores
//     aggTrade rows (a trade-only tape is refused), and the parse is sorted by ts.
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <sstream>
#include <string>
#include <vector>

#include "strategy/lead_signal.h"

namespace
{
void near(double got, double want, double tol, const char* what)
{
    if (!(std::abs(got - want) <= tol))
    {
        std::fprintf(stderr, "lead_signal_test: %s: got %.17g want %.17g\n", what, got, want);
        std::abort();
    }
}

const char* kHeader = "ts_ms,venue,symbol,kind,bid,ask,bid_sz,ask_sz,last,size,aggressor,recv_ms\n";

std::string tape(const std::vector<std::string>& rows)
{
    std::string out = kHeader;
    for (const auto& row : rows) out += row + "\n";
    return out;
}

toyquant::lead::LeadTape parse(const std::string& text, const std::string& symbol = "")
{
    std::istringstream in(text);
    toyquant::lead::LeadTape tape_out;
    std::string error;
    const bool ok = toyquant::lead::LeadTape::parse(in, symbol, tape_out, &error);
    if (!ok)
    {
        std::fprintf(stderr, "lead_signal_test: tape parse failed: %s\n", error.c_str());
        std::abort();
    }
    return tape_out;
}

toyquant::lead::Config blend_config(double w_ext)
{
    toyquant::lead::Config cfg;
    cfg.mode = toyquant::lead::Mode::FairCenter;
    cfg.w_ext = w_ext;
    cfg.rtt_ms = 130;
    cfg.max_age_ms = 3000;
    return cfg;
}

void test_tape_parse_and_filter()
{
    const std::string text = tape({
        "1000,binance_um,AIXBTUSDT,bookTicker,100.0,100.2,10,20,,,,\n",
        "1100,binance_um,AIXBTUSDT,aggTrade,,,,,100.1,5,buy,\n",
        "1200,binance_um,MEMEUSDT,bookTicker,2.0,2.2,10,20,,,,\n",
        "900,binance_um,AIXBTUSDT,bookTicker,99.0,99.2,10,20,,,,\n",
    });
    const auto all = parse(text, "AIXBT");
    // bookTicker only, symbol-filtered by substring, sorted by ts
    assert(all.size() == 2);
    assert(all.rows()[0].ts == 900);
    near(all.rows()[0].mid, 99.1, 1e-12, "row 0 mid");
    assert(all.rows()[1].ts == 1000);
    near(all.rows()[1].mid, 100.1, 1e-12, "row 1 mid");

    // an 11-column tape (no recv_ms) parses too
    const std::string text11 = "ts_ms,venue,symbol,kind,bid,ask,bid_sz,ask_sz,last,size,aggressor\n"
                               "500,binance_um,MEMEUSDT,bookTicker,2.0,2.4,1,1,,,\n";
    const auto eleven = parse(text11, "MEMEUSDT");
    assert(eleven.size() == 1);
    near(eleven.rows()[0].mid, 2.2, 1e-12, "11-col mid");

    // a trade-only tape is refused (no bookTicker rows)
    std::istringstream in("ts_ms,venue,symbol,kind,bid,ask,bid_sz,ask_sz,last,size,aggressor,recv_ms\n"
                          "1,binance_um,AIXBTUSDT,aggTrade,,,,,100.0,1,buy,\n");
    toyquant::lead::LeadTape empty_tape;
    std::string error;
    assert(toyquant::lead::LeadTape::parse(in, "AIXBT", empty_tape, &error));
    assert(empty_tape.empty());

    // a header without the required columns is an error
    std::istringstream bad("a,b,c\n1,2,3\n");
    toyquant::lead::LeadTape bad_tape;
    assert(!toyquant::lead::LeadTape::parse(bad, "", bad_tape, &error));
    assert(!error.empty());
}

void test_blend()
{
    // tape: one bookTicker row at t=1000 (mid 100.5), effective at 1000 + 130 = 1130
    const auto t = parse(tape({"1000,binance_um,AIXBTUSDT,bookTicker,100.0,101.0,10,20,,,,\n"}), "AIXBTUSDT");
    toyquant::lead::LeadState state;
    state.configure(blend_config(0.25));
    state.attach(&t);
    // before arrival: no external row, P_OKX exactly
    state.advance_to(1129);
    near(state.blend(100.0, 1129), 100.0, 0.0, "before arrival");
    assert(state.ext_mid() == 0.0);
    // at arrival: 0.75 * 100.0 + 0.25 * 100.5
    state.advance_to(1130);
    near(state.ext_mid(), 100.5, 1e-12, "ext mid");
    near(state.blend(100.0, 1130), 100.125, 1e-12, "blend w=0.25");
    // w_ext = 0 returns P_OKX bit-for-bit (no arithmetic)
    toyquant::lead::LeadState zero;
    zero.configure(blend_config(0.0));
    zero.attach(&t);
    zero.advance_to(1130);
    near(zero.blend(100.123456789, 1130), 100.123456789, 0.0, "w_ext = 0 exact");
    // max_age: exactly 3000 ms old is still used; 3001 ms old falls back
    zero.configure(blend_config(0.5));
    zero.attach(&t);
    zero.advance_to(1130);
    near(zero.blend(100.0, 1130 + 3000), 100.25, 1e-12, "at max age");
    near(zero.blend(100.0, 1130 + 3001), 100.0, 0.0, "past max age");
    // mode off leaves the base fair untouched even with a tape attached
    toyquant::lead::LeadState off;
    toyquant::lead::Config cfg;
    cfg.mode = toyquant::lead::Mode::Off;
    off.configure(cfg);
    off.attach(&t);
    off.advance_to(100000);
    near(off.blend(100.123456789, 100000), 100.123456789, 0.0, "mode off exact");
    assert(off.ext_mid() == 0.0);
}

void test_freeze_direction_and_delay()
{
    // up move: 100.0 at t=1000, 101.0 at t=1500 -> r = log(101/100)*1e4 = 99.5 bps >= 10 -> ask frozen
    const auto up = parse(tape({
        "1000,binance_um,AIXBTUSDT,bookTicker,99.9,100.1,10,20,,,,\n",
        "1500,binance_um,AIXBTUSDT,bookTicker,100.9,101.1,10,20,,,,\n",
    }), "AIXBTUSDT");
    toyquant::lead::Config cfg;
    cfg.mode = toyquant::lead::Mode::Freeze;
    cfg.move_bps = 10.0;
    cfg.window_ms = 500;
    cfg.cooldown_ms = 1000;
    cfg.rtt_ms = 130;
    toyquant::lead::LeadState state;
    state.configure(cfg);
    state.attach(&up);
    state.advance_to(1629);
    assert(state.triggers_total() == 0);
    assert(!state.bid_frozen(1629) && !state.ask_frozen(1629));
    state.advance_to(1630);  // 1500 + 130
    assert(state.triggers_ask() == 1 && state.triggers_bid() == 0);
    assert(state.freezes_ask() == 1);
    assert(state.ask_frozen(1630) && !state.bid_frozen(1630));
    assert(state.ask_frozen(2629));
    assert(!state.ask_frozen(2630));  // 1630 + 1000
    near(state.last_move_bps(), std::log(101.0 / 100.0) * 1e4, 1e-9, "last move bps");

    // down move: 101.0 -> 100.0 -> bid frozen
    const auto down = parse(tape({
        "1000,binance_um,AIXBTUSDT,bookTicker,100.9,101.1,10,20,,,,\n",
        "1500,binance_um,AIXBTUSDT,bookTicker,99.9,100.1,10,20,,,,\n",
    }), "AIXBTUSDT");
    toyquant::lead::LeadState dn;
    dn.configure(cfg);
    dn.attach(&down);
    dn.advance_to(1630);
    assert(dn.triggers_bid() == 1 && dn.triggers_ask() == 0);
    assert(dn.bid_frozen(1630) && !dn.ask_frozen(1630));
    assert(!dn.bid_frozen(2630));

    // below the threshold: no trigger
    const auto small = parse(tape({
        "1000,binance_um,AIXBTUSDT,bookTicker,100.0,100.1,10,20,,,,\n",
        "1500,binance_um,AIXBTUSDT,bookTicker,100.02,100.12,10,20,,,,\n",
    }), "AIXBTUSDT");
    toyquant::lead::LeadState quiet;
    quiet.configure(cfg);
    quiet.attach(&small);
    quiet.advance_to(100000);
    assert(quiet.triggers_total() == 0);
}

void test_offset_and_extension()
{
    // offset = -50 ms, rtt = 100 ms -> effective delay 50 ms: row at 1500 takes effect at 1550
    const auto t = parse(tape({
        "1000,binance_um,AIXBTUSDT,bookTicker,99.9,100.1,10,20,,,,\n",
        "1500,binance_um,AIXBTUSDT,bookTicker,100.9,101.1,10,20,,,,\n",
        "1600,binance_um,AIXBTUSDT,bookTicker,101.8,102.0,10,20,,,,\n",
    }), "AIXBTUSDT");
    toyquant::lead::Config cfg;
    cfg.mode = toyquant::lead::Mode::Freeze;
    cfg.move_bps = 10.0;
    cfg.window_ms = 500;
    cfg.cooldown_ms = 1000;
    cfg.rtt_ms = 100;
    cfg.offset_ms = -50;
    toyquant::lead::LeadState state;
    state.configure(cfg);
    state.attach(&t);
    state.advance_to(1549);
    assert(state.triggers_total() == 0);
    state.advance_to(1550);
    assert(state.triggers_ask() == 1);
    assert(state.ask_frozen(1550));
    // the second up row at 1600 has r = log(101.9/100.9)*1e4 = 98.6 bps and takes effect at 1650, extending the
    // freeze to 1650 + 1000 = 2650 (not shortening it, and not resetting to a shorter window)
    state.advance_to(1650);
    assert(state.triggers_ask() == 2);
    assert(state.freezes_ask() == 2);
    assert(state.freeze_until_ask() == 2650);
    assert(state.ask_frozen(2649));
    assert(!state.ask_frozen(2650));

    // a second qualifying row that does NOT extend the freeze (two rows in the same ms bucket of effect) is counted as
    // a trigger but not as a new freeze
    const auto twin = parse(tape({
        "1000,binance_um,AIXBTUSDT,bookTicker,99.9,100.1,10,20,,,,\n",
        "1500,binance_um,AIXBTUSDT,bookTicker,100.9,101.1,10,20,,,,\n",
    }), "AIXBTUSDT");
    toyquant::lead::LeadState one;
    one.configure(cfg);
    one.attach(&twin);
    one.advance_to(1550);
    assert(one.triggers_ask() == 1 && one.freezes_ask() == 1);
    near(one.freeze_until_ask(), 2550, 0.0, "freeze until");
}

void test_no_lookahead_on_engine_clock()
{
    // The tape's rows are all in the future of the view: nothing may be visible, even though the tape file is loaded.
    const auto t = parse(tape({
        "5000,binance_um,AIXBTUSDT,bookTicker,99.9,100.1,10,20,,,,\n",
        "5500,binance_um,AIXBTUSDT,bookTicker,100.9,101.1,10,20,,,,\n",
    }), "AIXBTUSDT");
    toyquant::lead::Config cfg;
    cfg.mode = toyquant::lead::Mode::Both;
    cfg.w_ext = 0.3;
    cfg.rtt_ms = 130;
    cfg.move_bps = 10.0;
    toyquant::lead::LeadState state;
    state.configure(cfg);
    state.attach(&t);
    for (uint64_t now = 0; now < 5130; now += 10)
    {
        state.advance_to(now);
        assert(state.ext_mid() == 0.0);
        assert(state.triggers_total() == 0);
        near(state.blend(100.0, now), 100.0, 0.0, "no look-ahead blend");
    }
    state.advance_to(5130);  // 5000 + 130: the first row arrives; it has no 500 ms history yet, so no trigger
    near(state.ext_mid(), 100.0, 1e-12, "first ext at its effective time");
    assert(state.triggers_total() == 0);
    state.advance_to(5629);  // 5500 + 130 is still in the future
    near(state.ext_mid(), 100.0, 1e-12, "second row not visible yet");
    assert(state.triggers_total() == 0);
    state.advance_to(5630);  // 5500 + 130: the up move (100 -> 101) arms the ask freeze
    near(state.ext_mid(), 101.0, 1e-12, "ext after second arrival");
    assert(state.triggers_total() == 1);
    assert(state.triggers_ask() == 1 && state.ask_frozen(5630) && !state.bid_frozen(5630));
}

void test_empty_tape_state()
{
    // no tape attached (default off) is inert
    toyquant::lead::LeadState state;
    toyquant::lead::Config cfg;
    cfg.mode = toyquant::lead::Mode::Both;
    cfg.w_ext = 0.4;
    state.configure(cfg);
    state.advance_to(1000000);
    near(state.blend(100.0, 1000000), 100.0, 0.0, "no tape -> base");
    assert(state.triggers_total() == 0);
    assert(!state.freeze_active(1000000));
}
}  // namespace

int main()
{
    test_tape_parse_and_filter();
    test_blend();
    test_freeze_direction_and_delay();
    test_offset_and_extension();
    test_no_lookahead_on_engine_clock();
    test_empty_tape_state();
    std::printf("lead_signal_test: OK\n");
    return 0;
}
