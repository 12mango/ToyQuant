#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

#include "app/app_config.h"
#include "exchange/iteration_policy.h"
#include "strategy/decouple/age_decay.h"
#include "strategy/decouple/btc_impulse.h"
#include "exchange/shadow_state.h"
#include "orderbook/l2_market_view.h"
#include "strategy/maker/l2_market_maker_base.h"

// The Phase-0 iteration policy (I1/I2/I3, default off): the pure arithmetic against the pinned draft's numbers, the
// shadow accessors the policy reads, and the strategy's actual quotes under each flag (size, delta0 half-width, L5
// reduce-only silent, vol-scaled cap and skew comfort) plus the off path's equality.  It is a unit test of the
// mechanism, not a replay: no fills or PnL are asserted.
namespace
{
constexpr double kTick = 1e-4;
constexpr uint64_t kContract = 10'000'000ULL;  // 1 UP contract = 1e7 engine units
constexpr const char* kSym = "UP-USDT-SWAP";

bool near(double a, double b, double eps = 1e-9)
{
    return std::abs(a - b) <= eps;
}

ExternalLevel lvl(double price, double contracts)
{
    return ExternalLevel{price, static_cast<uint64_t>(std::llround(contracts * static_cast<double>(kContract)))};
}

// A stable five-level book around a touch.
void feed_depth(ShadowState& shadow, double bid_px, double ask_px, uint64_t ts_ms, double bid_ct = 50.0,
                double ask_ct = 50.0)
{
    ExternalLevel bids[] = {lvl(bid_px, bid_ct), lvl(bid_px - kTick, 60.0), lvl(bid_px - 2 * kTick, 70.0),
                            lvl(bid_px - 3 * kTick, 80.0), lvl(bid_px - 4 * kTick, 90.0)};
    ExternalLevel asks[] = {lvl(ask_px, ask_ct), lvl(ask_px + kTick, 60.0), lvl(ask_px + 2 * kTick, 70.0),
                            lvl(ask_px + 3 * kTick, 80.0), lvl(ask_px + 4 * kTick, 90.0)};
    shadow.on_l2_depth(kSym, bids, 5, asks, 5, ts_ms);
}

// Warm the 30 s EWMA sigma_short: 31 one-second returns from a mid alternating between `lo` and `hi`.
void warm_sigma(ShadowState& shadow, double lo, double hi, uint64_t start_ms = 1'000'000)
{
    for (int i = 0; i <= 34; ++i)
    {
        const double mid = (i % 2 == 0) ? (lo + kTick / 2.0) : (hi + kTick / 2.0);
        feed_depth(shadow, mid - kTick / 2.0, mid + kTick / 2.0, start_ms + static_cast<uint64_t>(i) * 1000);
    }
}

// Warm the 15-min rv15: `seconds` one-second returns (>= 901 gives the 900-slot window) from a mid alternating
// between `lo` and `hi`.
void warm_rv15(ShadowState& shadow, double lo, double hi, int seconds = 905, uint64_t start_ms = 3'000'000)
{
    for (int i = 0; i <= seconds; ++i)
    {
        const double mid = (i % 2 == 0) ? (lo + kTick / 2.0) : (hi + kTick / 2.0);
        feed_depth(shadow, mid - kTick / 2.0, mid + kTick / 2.0, start_ms + static_cast<uint64_t>(i) * 1000,
                   30.0, 30.0);
    }
}

L2MarketView make_view(double bid, double ask, uint64_t ts, double bid_ct = 50.0, double ask_ct = 50.0)
{
    L2MarketView view;
    view.symbol = SymbolName(kSym);
    view.ts = ts;
    view.local_ts = ts;
    view.top.bid_price = bid;
    view.top.ask_price = ask;
    view.top.bid_size = static_cast<uint64_t>(std::llround(bid_ct * static_cast<double>(kContract)));
    view.top.ask_size = static_cast<uint64_t>(std::llround(ask_ct * static_cast<double>(kContract)));
    view.micro_price = 0.5 * (bid + ask);
    for (std::size_t i = 0; i < L2MarketView::kSnapshotLevels; ++i)
    {
        view.bid_levels[i] = DepthLevelSnapshot{bid - static_cast<double>(i) * kTick,
                                                std::max(0.0, bid_ct - static_cast<double>(i))};
        view.ask_levels[i] = DepthLevelSnapshot{ask + static_cast<double>(i) * kTick,
                                                std::max(0.0, ask_ct - static_cast<double>(i))};
    }
    view.bid_depth = view.top.bid_size;
    view.ask_depth = view.top.ask_size;
    view.bid_top5_depth = view.top.bid_size;
    view.ask_top5_depth = view.top.ask_size;
    view.depth_imbalance = 0.0;
    return view;
}

// An OKX-like 10/50 UP maker config: tick 1e-4, 10 ct clip (1e8 units), 50 ct cap (5e8), 1 ct = 1e7 units,
// contract_size 10 tokens, multiplier 1.  The signal is Baseline (fair = mid) so the quote geometry is the policy's.
L2MarketMakerBaseConfig okx_config()
{
    L2MarketMakerBaseConfig c;
    c.risk.inventory_limit = 500'000'000;
    c.quote.order_size = 100'000'000;
    c.quote.min_order_quantity = 10'000'000;
    c.quote.base_spread = 3 * kTick;
    c.quote.tick_size = kTick;
    c.quote.units_per_contract = static_cast<double>(kContract);
    c.quote.lot_size = 1;
    c.quote.contract_size = 10.0;
    c.quote.multiplier = 1.0;
    c.quote.refresh_price_ticks = 1;
    c.signal.signal_mode = L2SignalMode::Baseline;
    c.signal.imbalance_shift = 0.0;
    c.signal.trade_imbalance_shift = 0.0;
    c.signal.flow_guard = false;
    return c;
}
}  // namespace

int main()
{
    // -------------------------------------------------------------------------------------------------
    // 1. I1 pure arithmetic: tick_bps, E[AS], delta0, the tick rounding across the old bands and the
    //    current tick.  Numbers from the pinned draft (okx-dimensionless-config-draft-2026-12-19.md §2.3).
    // -------------------------------------------------------------------------------------------------
    {
        assert(near(iteration::tick_bps_at(1e-4, 0.04555), 21.9539, 1e-3));
        assert(near(iteration::tick_bps_at(1e-4, 0.172), 5.8140, 1e-3));
        // E[AS] = max(17.583, AS5(q), 2.4*tick): the 5 s floor is the asymptote, so q cannot lower it.
        assert(near(iteration::e_as_bps(5.8, 0.0), 17.583, 1e-9));
        assert(near(iteration::e_as_bps(5.8, 500.0), 17.583, 1e-9));
        assert(near(iteration::e_as_bps(5.8, 2.0), 17.583, 1e-9));
        assert(near(iteration::e_as_bps(21.74, 0.0), 2.4 * 21.74, 1e-9));
        assert(near(iteration::e_as_bps(9.1, 0.0), 2.4 * 9.1, 1e-9));
        assert(near(iteration::as5_q_bps(0.0), 17.583 - 7.745, 1e-9));
        assert(iteration::as5_q_bps(0.0) < iteration::kAs5FloorBps);

        // delta0 ticks across the 31-day old bands (E[AS] floor), with the band sigma_short from the draft table.
        assert(iteration::delta0_ticks(4.20, 3.42) == 5);
        assert(iteration::delta0_ticks(4.70, 3.16) == 5);
        assert(iteration::delta0_ticks(5.23, 3.48) == 4);
        assert(iteration::delta0_ticks(5.92, 4.57) == 4);
        assert(iteration::delta0_ticks(7.22, 3.64) == 3);
        assert(iteration::delta0_ticks(9.10, 2.93) == 3);
        // Old 5.8 bps tick (price 0.172): delta0 = 2 + 17.583 + 4.57*sqrt(0.498) = 22.81 bps = 3.93 -> 4 ticks.
        assert(near(iteration::delta0_bps(5.8, 4.57), 22.81, 0.01));
        assert(iteration::delta0_ticks(5.8, 4.57) == 4);
        // Current tick 21.74 (0.046): all-in AS binds; order-time sigma 5.62 -> 2.67 ticks -> 3; clock 3.62 -> 2.61 -> 3.
        assert(near(iteration::delta0_bps(21.74, 5.62), 58.14, 0.02));
        assert(iteration::delta0_ticks(21.74, 5.62) == 3);
        assert(iteration::delta0_ticks(21.74, 3.62) == 3);
        // Rounding: nearest tick, ties up, min 1 tick.
        assert(iteration::delta0_ticks(5.595142857, 0.0) == 4);  // 19.583 / 5.5951 = 3.5 exactly -> 4
        assert(iteration::delta0_ticks(5.61, 0.0) == 3);         // 3.49 -> 3
        assert(iteration::delta0_ticks(0.0, 3.0) == 1);          // no tick -> min 1
    }

    // -------------------------------------------------------------------------------------------------
    // 2. I2 pure arithmetic: L5 EV, silent boundary and the auto-silent price line.
    // -------------------------------------------------------------------------------------------------
    {
        // Old bands at capture 3.0: -6.98 / -5.49 / -3.89 / -1.82 / +2.06 / +3.46 bps.
        assert(near(iteration::l5_ev_bps(4.20, 3.0), -6.983, 0.01));
        assert(near(iteration::l5_ev_bps(4.70, 3.0), -5.483, 0.01));
        assert(near(iteration::l5_ev_bps(5.23, 3.0), -3.893, 0.01));
        assert(near(iteration::l5_ev_bps(5.92, 3.0), -1.823, 0.01));
        assert(near(iteration::l5_ev_bps(7.22, 3.0), 2.077, 0.01));
        assert(near(iteration::l5_ev_bps(9.10, 3.0), 3.457, 0.01));
        // Current tick 21.74: +11.04 bps.
        assert(near(iteration::l5_ev_bps(21.74, 3.0), 11.037, 0.01));
        // EV = 0 at tick (2 + 17.583)/3 = 6.5277 -> UP price 0.1532.  Silent below (higher price), active above.
        const double boundary_tick = (2.0 + 17.583) / 3.0;
        assert(near(iteration::l5_ev_bps(boundary_tick, 3.0), 0.0, 1e-9));
        assert(iteration::l5_silent(iteration::l5_ev_bps(1.0 / 0.1532 - 1e-4, 3.0), 0.0));  // tick 6.528 -> -0.001
        assert(!iteration::l5_silent(iteration::l5_ev_bps(1.0 / 0.1528, 3.0), 0.0));
        // UP at 0.153 is just above the boundary (EV +0.02, active); 0.154 is silent.  DNA at 0.178
        // (capture 3.483), NES at 0.156 (capture 3.058), OL at 0.152 (capture 2.97).
        assert(!iteration::l5_silent(iteration::l5_ev_bps(1.0 / 0.153, 3.0), 0.0));
        assert(iteration::l5_silent(iteration::l5_ev_bps(1.0 / 0.154, 3.0), 0.0));
        assert(iteration::l5_silent(iteration::l5_ev_bps(1.0 / 0.178, 3.483), 0.0));
        assert(!iteration::l5_silent(iteration::l5_ev_bps(1.0 / 0.175, 3.483), 0.0));
        assert(!iteration::l5_silent(iteration::l5_ev_bps(1.0 / 0.156, 3.058), 0.0));
        assert(iteration::l5_silent(iteration::l5_ev_bps(1.0 / 0.157, 3.058), 0.0));
        assert(iteration::l5_silent(iteration::l5_ev_bps(1.0 / 0.152, 2.97), 0.0));
        assert(!iteration::l5_silent(iteration::l5_ev_bps(1.0 / 0.1515, 2.97), 0.0));
        // Margin: silent while EV <= margin; default 0 puts the edge on the silent side; a positive margin widens it.
        assert(iteration::l5_silent(0.0, 0.0));
        assert(!iteration::l5_silent(0.001, 0.0));
        assert(iteration::l5_silent(2.0, 2.0));
        assert(!iteration::l5_silent(2.001, 2.0));
    }

    // -------------------------------------------------------------------------------------------------
    // 3. I1 TargetNotional: round(TargetNotional / (P * ctVal)) contracts, clipped to lot/min/max.
    // -------------------------------------------------------------------------------------------------
    {
        // 4.555 USD at 10 tokens/ct: 10 ct at 0.0456, 5 at 0.091, 20 at 0.0228; the old band prices 2/2/2/3/3/4.
        assert(iteration::target_notional_contracts(4.555, 0.0456, 10.0, 1, 0, 1) == 10);
        assert(iteration::target_notional_contracts(4.555, 0.091, 10.0, 1, 0, 1) == 5);
        assert(iteration::target_notional_contracts(4.555, 0.0228, 10.0, 1, 0, 1) == 20);
        assert(iteration::target_notional_contracts(4.555, 0.144, 10.0, 1, 0, 1) == 3);
        assert(iteration::target_notional_contracts(4.555, 0.238, 10.0, 1, 0, 1) == 2);
        assert(iteration::target_notional_contracts(4.555, 0.213, 10.0, 1, 0, 1) == 2);
        assert(iteration::target_notional_contracts(4.555, 0.191, 10.0, 1, 0, 1) == 2);
        assert(iteration::target_notional_contracts(4.555, 0.169, 10.0, 1, 0, 1) == 3);
        assert(iteration::target_notional_contracts(4.555, 0.139, 10.0, 1, 0, 1) == 3);
        assert(iteration::target_notional_contracts(4.555, 0.110, 10.0, 1, 0, 1) == 4);
        // Clip to the minimum, the maximum and the lot grid; a zero/negative notional is off.
        assert(iteration::target_notional_contracts(4.555, 1.0, 10.0, 1, 0, 1) == 1);
        assert(iteration::target_notional_contracts(4.555, 1.0, 10.0, 3, 0, 1) == 3);
        assert(iteration::target_notional_contracts(4.555, 0.0456, 10.0, 1, 5, 1) == 5);
        assert(iteration::target_notional_contracts(4.555, 0.0456, 10.0, 1, 0, 4) == 8);  // 10 rounded down to the lot
        assert(iteration::target_notional_contracts(0.0, 0.0456, 10.0, 1, 0, 1) == 0);
        assert(iteration::target_notional_contracts(4.555, 0.0, 10.0, 1, 0, 1) == 0);
        // 1 contract = 10 tokens: the same $4.555 at 0.0456 is 10 ct, never 100 (the ctVal vs multiplier unit bug).
        assert(iteration::target_notional_contracts(4.555, 0.04555, 10.0, 1, 0, 1) == 10);
    }

    // 3b. Owner P1 (2026-12-20) merged clip: clip = min(target, S_MAX*q_med, room) per side, lot/min flooring,
    // q_med=0 fallback, the thin-book cap below the venue minimum and the room lock.
    {
        bool sb = false, rb = false, fb = false;
        // target 18 ct (8 USD at 0.045), S_MAX 4%: q_med 1341 -> cap 53 > 18 -> target 18 (no share bound).
        assert(iteration::p1_clip_contracts(18, 1341.0, 0.04, -1, 1, 1, &sb, &rb, &fb) == 18);
        assert(!sb && !rb && !fb);
        // S_MAX*q_med binds: q_med 500 -> 20 < target 36 (16 USD at 0.045); q_med 300 -> 12; q_med 100 -> 4.
        assert(iteration::p1_clip_contracts(36, 500.0, 0.04, -1, 1, 1, &sb) == 20 && sb);
        sb = false;
        assert(iteration::p1_clip_contracts(36, 300.0, 0.04, -1, 1, 1, &sb) == 12 && sb);
        assert(iteration::p1_clip_contracts(36, 100.0, 0.04, -1, 1, 1) == 4);
        // q_med 800 with target 36 -> cap 32; target 18 -> 18; 2% at q_med 1208 -> 24; 1% at 1341 -> 13.
        assert(iteration::p1_clip_contracts(36, 800.0, 0.04, -1, 1, 1) == 32);
        assert(iteration::p1_clip_contracts(18, 800.0, 0.04, -1, 1, 1) == 18);
        assert(iteration::p1_clip_contracts(27, 1208.0, 0.02, -1, 1, 1) == 24);
        assert(iteration::p1_clip_contracts(18, 1341.0, 0.01, -1, 1, 1) == 13);
        // The thin-book cap cannot fund the venue minimum: q_med 20 -> 0.8 -> 0; 25 -> 1 ct; min 2 with q_med 40
        // (1.6) -> 0.
        assert(iteration::p1_clip_contracts(18, 20.0, 0.04, -1, 1, 1) == 0);
        assert(iteration::p1_clip_contracts(18, 25.0, 0.04, -1, 1, 1) == 1);
        assert(iteration::p1_clip_contracts(18, 40.0, 0.04, -1, 1, 2) == 0);
        // q_med = 0: the share cap is inactive (fallback), the clip is min(target, room): 18 without room; 12 with
        // room 12; 0 with room 0; 2 with room 2; target 0 -> 0.
        fb = false;
        assert(iteration::p1_clip_contracts(18, 0.0, 0.04, -1, 1, 1, &sb, &rb, &fb) == 18 && fb && !sb && !rb);
        assert(iteration::p1_clip_contracts(18, 0.0, 0.04, 12, 1, 1) == 12);
        assert(iteration::p1_clip_contracts(18, 0.0, 0.04, 0, 1, 1) == 0);
        assert(iteration::p1_clip_contracts(18, 0.0, 0.04, 2, 1, 1) == 2);
        assert(iteration::p1_clip_contracts(0, 1341.0, 0.04, -1, 1, 1) == 0);
        // Room lock: target 36, share cap 40 (q_med 1000, 4%): room 20 -> 20 (room binds); room 10 -> 10; room 35 ->
        // 35; room 36 -> 36; room 40 -> 36 (room not bound); room -1 -> no lock -> 36.
        rb = false; sb = false;
        assert(iteration::p1_clip_contracts(36, 1000.0, 0.04, 20, 1, 1, &sb, &rb) == 20 && rb && !sb);
        assert(iteration::p1_clip_contracts(36, 1000.0, 0.04, 10, 1, 1) == 10);
        assert(iteration::p1_clip_contracts(36, 1000.0, 0.04, 35, 1, 1) == 35);
        assert(iteration::p1_clip_contracts(36, 1000.0, 0.04, 36, 1, 1) == 36);
        rb = false;
        assert(iteration::p1_clip_contracts(36, 1000.0, 0.04, 40, 1, 1, &sb, &rb) == 36 && !rb);
        rb = false;
        assert(iteration::p1_clip_contracts(36, 1000.0, 0.04, -1, 1, 1, &sb, &rb) == 36 && !rb);
        // Room below the venue minimum: room 0 -> 0; room 1 with min 2 -> 0; lot 2: room 21 floors to 20; room 1 ->
        // 0; room 19 with target 18 -> 18 (target binds, room not).
        rb = false;
        assert(iteration::p1_clip_contracts(36, 1000.0, 0.04, 0, 1, 1, &sb, &rb) == 0 && rb);
        rb = false;
        assert(iteration::p1_clip_contracts(36, 1000.0, 0.04, 1, 1, 2, &sb, &rb) == 0 && rb);
        rb = false;
        assert(iteration::p1_clip_contracts(36, 1000.0, 0.04, 21, 2, 1, &sb, &rb) == 20 && rb);
        rb = false;
        assert(iteration::p1_clip_contracts(36, 1000.0, 0.04, 1, 2, 1, &sb, &rb) == 0 && rb);
        rb = false;
        assert(iteration::p1_clip_contracts(18, 1000.0, 0.04, 19, 1, 1, &sb, &rb) == 18 && !rb);
        // Both constraints: q_med 500 (cap 20), room 15 -> 15 with both bounds; room 25 -> 20 (share only).
        sb = false; rb = false;
        assert(iteration::p1_clip_contracts(36, 500.0, 0.04, 15, 1, 1, &sb, &rb) == 15 && sb && rb);
        sb = false; rb = false;
        assert(iteration::p1_clip_contracts(36, 500.0, 0.04, 25, 1, 1, &sb, &rb) == 20 && sb && !rb);
        // S_MAX = 0 (cap off): min(target, room), no fallback; lot 2: target 17 -> 16; 1% at q_med 900 -> 9.
        fb = false;
        assert(iteration::p1_clip_contracts(18, 20.0, 0.0, -1, 1, 1, &sb, &rb, &fb) == 18 && !fb);
        assert(iteration::p1_clip_contracts(17, 1341.0, 0.0, -1, 2, 1) == 16);
        assert(iteration::p1_clip_contracts(27, 900.0, 0.01, -1, 1, 1) == 9);
        // sample_median: odd, even (mean of the middle two), empty and unsorted.
        assert(iteration::sample_median({5.0}) == 5.0);
        assert(iteration::sample_median({3.0, 1.0, 2.0}) == 2.0);
        assert(iteration::sample_median({4.0, 1.0, 3.0, 2.0}) == 2.5);
        assert(iteration::sample_median({}) == 0.0);
        assert(iteration::sample_median({100.0, 20.0, 30.0, 40.0, 50.0}) == 40.0);
    }

    // 3c. Owner P1 room-lock helper (2026-12-20 fix): room = limit - |position| - same-side working/pending, split
    // across the orders the view sends per adding side (1 primary + extra layers).  Covers the working set netting
    // (pending/resting/second layer), partial fills, a cancel releasing room, and the near-cap room.
    {
        const int64_t L = 690'000'000;  // 69 ct in engine units
        // Flat, no working: 69 ct at one order/side; 34 ct at two (1 primary + 1 extra layer).
        assert(iteration::adding_room_contracts(L, 0, 0, 10'000'000.0, 1) == 69);
        assert(iteration::adding_room_contracts(L, 0, 0, 10'000'000.0, 2) == 34);
        // Pending/resting nets out: 35 ct working leaves 34 (one order) / 17 (two orders); a resting second layer
        // (35 + 34 = 69 working) leaves 0.
        assert(iteration::adding_room_contracts(L, 0, 350'000'000, 10'000'000.0, 1) == 34);
        assert(iteration::adding_room_contracts(L, 0, 350'000'000, 10'000'000.0, 2) == 17);
        assert(iteration::adding_room_contracts(L, 0, 690'000'000, 10'000'000.0, 2) == 0);
        // Partial fill: pos 20 ct, working 15 ct (the remainder of a 35-ct order) -> room 34 (one) / 17 (two);
        // pos 20 with the second layer still working (49 ct) -> 0.
        assert(iteration::adding_room_contracts(L, 200'000'000, 150'000'000, 10'000'000.0, 1) == 34);
        assert(iteration::adding_room_contracts(L, 200'000'000, 150'000'000, 10'000'000.0, 2) == 17);
        assert(iteration::adding_room_contracts(L, 200'000'000, 490'000'000, 10'000'000.0, 1) == 0);
        // Cancel releases room: working 0, pos 20 -> 49 (one) / 24 (two).
        assert(iteration::adding_room_contracts(L, 200'000'000, 0, 10'000'000.0, 1) == 49);
        assert(iteration::adding_room_contracts(L, 200'000'000, 0, 10'000'000.0, 2) == 24);
        // Near cap: pos 60 -> 9 (one) / 4 (two); pos 60 with 9 ct working -> 0; pos 68 at two orders -> 0.
        assert(iteration::adding_room_contracts(L, 600'000'000, 0, 10'000'000.0, 1) == 9);
        assert(iteration::adding_room_contracts(L, 600'000'000, 0, 10'000'000.0, 2) == 4);
        assert(iteration::adding_room_contracts(L, 600'000'000, 90'000'000, 10'000'000.0, 1) == 0);
        assert(iteration::adding_room_contracts(L, 680'000'000, 0, 10'000'000.0, 2) == 0);
        // 20-ct cap: pos 19.5 -> 0; pos 17 -> 3 (one) / 1 (two); a zero limit, upc or order count leaves 0.
        assert(iteration::adding_room_contracts(200'000'000, 195'000'000, 0, 10'000'000.0, 1) == 0);
        assert(iteration::adding_room_contracts(200'000'000, 170'000'000, 0, 10'000'000.0, 1) == 3);
        assert(iteration::adding_room_contracts(200'000'000, 170'000'000, 0, 10'000'000.0, 2) == 1);
        assert(iteration::adding_room_contracts(0, 0, 0, 10'000'000.0, 1) == 0);
        assert(iteration::adding_room_contracts(L, 0, 0, 0.0, 1) == 0);
        assert(iteration::adding_room_contracts(L, 0, 0, 10'000'000.0, 0) == 0);
    }

    // 3d. Owner P1 skew curve (2026-12-20): linear = the recorded arithmetic; convex/stepped give less at low/mid
    // inventory and reach the same give at |u| = 1; the curve is applied to u = position/comfort (I3-aware via C_eff).
    {
        using iteration::SkewCurve;
        for (double u : {-1.0, -0.5, -0.25, 0.0, 0.25, 0.5, 1.0})
            assert(iteration::skew_curve_value(u, SkewCurve::Linear, 2.0, 0.5) == u);
        // convex: p=2 |u|^2 sign, p=3 |u|^3, p=1 linear; same at |u|=1.
        assert(near(iteration::skew_curve_value(0.5, SkewCurve::Convex, 2.0, 0.5), 0.25, 1e-12));
        assert(near(iteration::skew_curve_value(-0.5, SkewCurve::Convex, 2.0, 0.5), -0.25, 1e-12));
        assert(near(iteration::skew_curve_value(0.5, SkewCurve::Convex, 3.0, 0.5), 0.125, 1e-12));
        assert(near(iteration::skew_curve_value(1.0, SkewCurve::Convex, 2.0, 0.5), 1.0, 1e-12));
        assert(near(iteration::skew_curve_value(-1.0, SkewCurve::Convex, 3.0, 0.5), -1.0, 1e-12));
        assert(near(iteration::skew_curve_value(0.5, SkewCurve::Convex, 1.0, 0.5), 0.5, 1e-12));
        // stepped: zero below the knee, linear to full above; K=0.25; K=0 equals linear above zero.
        assert(iteration::skew_curve_value(0.25, SkewCurve::Stepped, 2.0, 0.5) == 0.0);
        assert(iteration::skew_curve_value(0.5, SkewCurve::Stepped, 2.0, 0.5) == 0.0);
        assert(near(iteration::skew_curve_value(0.75, SkewCurve::Stepped, 2.0, 0.5), 0.5, 1e-12));
        assert(near(iteration::skew_curve_value(-0.75, SkewCurve::Stepped, 2.0, 0.5), -0.5, 1e-12));
        assert(near(iteration::skew_curve_value(1.0, SkewCurve::Stepped, 2.0, 0.5), 1.0, 1e-12));
        assert(near(iteration::skew_curve_value(0.5, SkewCurve::Stepped, 2.0, 0.25), 1.0 / 3.0, 1e-12));
        assert(near(iteration::skew_curve_value(0.6, SkewCurve::Stepped, 2.0, 0.0), 0.6, 1e-12));
        // clamps: |u|>1, knee >= 1, power < 1 (linear).
        assert(near(iteration::skew_curve_value(2.0, SkewCurve::Convex, 2.0, 0.5), 1.0, 1e-12));
        assert(near(iteration::skew_curve_value(-2.0, SkewCurve::Stepped, 2.0, 0.5), -1.0, 1e-12));
        assert(near(iteration::skew_curve_value(1.0, SkewCurve::Stepped, 2.0, 5.0), 1.0, 1e-12));
        assert(near(iteration::skew_curve_value(0.5, SkewCurve::Convex, 0.5, 0.5), 0.5, 1e-12));
    }

    // 3e. Chain 1 USD-ized cap (replay-only, default off): L_max,USD = K*N0, the per-view contract cap
    // L0_ct(P) = max(1, floor(K*N0/(P*ctVal))) at the reference mid P, and the linked session risk envelope.
    {
        const double n0 = 4.30;
        const double ct = 10.0;  // UP: 10 tokens per contract
        // Anchor: K=4 -> L_max,USD = 17.20 and 50 ct at P=0.0344 (the exact-50 anchor); K=8 -> 100, K=12 -> 150.
        assert(near(iteration::usd_cap_l_max_usd(4.0, n0), 17.20, 1e-12));
        assert(iteration::usd_cap_contracts(4.0, n0, 0.0344, ct) == 50);
        assert(iteration::usd_cap_contracts(8.0, n0, 0.0344, ct) == 100);
        assert(iteration::usd_cap_contracts(12.0, n0, 0.0344, ct) == 150);
        // Measured 0.034 frame mids: 0.03575 -> 48 ct, 0.03675 -> 46 ct; 0.034 and 0.03415 -> 50 ct.
        assert(iteration::usd_cap_contracts(4.0, n0, 0.03575, ct) == 48);
        assert(iteration::usd_cap_contracts(4.0, n0, 0.03675, ct) == 46);
        assert(iteration::usd_cap_contracts(4.0, n0, 0.034, ct) == 50);
        assert(iteration::usd_cap_contracts(4.0, n0, 0.03415, ct) == 50);
        // Regime caps: old75 mid 0.1919 -> 8/17/26 ct; 7w mid 0.0772 -> 22/44/66 ct; 0.034-frame mid 0.036 ->
        // 47/95/143 ct (floor, never rounded up past L_max,USD).
        assert(iteration::usd_cap_contracts(4.0, n0, 0.1919, ct) == 8);
        assert(iteration::usd_cap_contracts(8.0, n0, 0.1919, ct) == 17);
        assert(iteration::usd_cap_contracts(12.0, n0, 0.1919, ct) == 26);
        assert(iteration::usd_cap_contracts(4.0, n0, 0.0772, ct) == 22);
        assert(iteration::usd_cap_contracts(8.0, n0, 0.0772, ct) == 44);
        assert(iteration::usd_cap_contracts(12.0, n0, 0.0772, ct) == 66);
        assert(iteration::usd_cap_contracts(4.0, n0, 0.036, ct) == 47);
        assert(iteration::usd_cap_contracts(8.0, n0, 0.036, ct) == 95);
        assert(iteration::usd_cap_contracts(12.0, n0, 0.036, ct) == 143);
        // Floor and max(1, ...): a price so high the USD cap is below one contract still leaves one contract; a
        // non-positive or missing input is off/zero rather than a division.
        assert(iteration::usd_cap_contracts(4.0, n0, 100.0, ct) == 1);
        assert(iteration::usd_cap_contracts(4.0, n0, 0.0, ct) == 0);
        assert(iteration::usd_cap_contracts(0.0, n0, 0.0344, ct) == 0);
        assert(iteration::usd_cap_contracts(4.0, 0.0, 0.0344, ct) == 0);
        assert(iteration::usd_cap_contracts(4.0, n0, 0.0344, 0.0) == 0);
        assert(iteration::usd_cap_l_max_usd(4.0, 0.0) == 0.0);
        // Linked risk envelope: 1x K=4 -> stop 32.00 and exposure 132.80 exactly; 2x -> 64/265.6; 3x -> 96/398.4.
        assert(near(iteration::kUsdCapAnchorLMaxUsd, 17.20, 1e-12));
        assert(near(iteration::kUsdCapStopMult, 32.0 / 17.20, 1e-15));
        assert(near(iteration::kUsdCapExposureMult, 132.8 / 17.20, 1e-15));
        const double l4 = iteration::usd_cap_l_max_usd(4.0, n0);
        const double l8 = iteration::usd_cap_l_max_usd(8.0, n0);
        const double l12 = iteration::usd_cap_l_max_usd(12.0, n0);
        assert(near(iteration::usd_cap_linked_loss_usd(l4, iteration::kUsdCapStopMult), 32.0, 1e-12));
        assert(near(iteration::usd_cap_linked_exposure_usd(l4, iteration::kUsdCapExposureMult), 132.80, 1e-12));
        assert(near(iteration::usd_cap_linked_loss_usd(l8, iteration::kUsdCapStopMult), 64.0, 1e-12));
        assert(near(iteration::usd_cap_linked_exposure_usd(l8, iteration::kUsdCapExposureMult), 265.60, 1e-12));
        assert(near(iteration::usd_cap_linked_loss_usd(l12, iteration::kUsdCapStopMult), 96.0, 1e-12));
        assert(near(iteration::usd_cap_linked_exposure_usd(l12, iteration::kUsdCapExposureMult), 398.40, 1e-12));
        // Overrides replace the ratios only; the anchor L_max is unchanged.
        assert(near(iteration::usd_cap_linked_loss_usd(l4, 2.0), 34.40, 1e-12));
        assert(near(iteration::usd_cap_linked_exposure_usd(l4, 5.0), 86.00, 1e-12));
    }

    // 3f. A1 v3.1 soft-age taper arithmetic: m = (1-u)^P at representative u and the clip_taper_quantity rounding
    // (lot floor + min-lot clamp = m_floor = min_order_quantity/base_clip, never above the untapered clip).
    {
        // One clip at K=12 -> u = 1/12, m = (11/12)^2 = 0.840278; K=8 -> u = 1/8, m = (7/8)^2 = 0.765625.
        assert(near(iteration::clip_taper_factor(1.0 / 12.0, 2.0), 0.8402777777777778, 1e-12));
        assert(near(iteration::clip_taper_factor(1.0 / 8.0, 2.0), 0.765625, 1e-12));
        assert(near(iteration::clip_taper_factor(0.0, 2.0), 1.0, 1e-12));
        assert(near(iteration::clip_taper_factor(0.5, 2.0), 0.25, 1e-12));
        assert(near(iteration::clip_taper_factor(0.8, 2.0), 0.04, 1e-12));
        assert(near(iteration::clip_taper_factor(1.0, 2.0), 0.0, 1e-12));
        assert(near(iteration::clip_taper_factor(0.5, 1.0), 0.5, 1e-12));
        assert(near(iteration::clip_taper_factor(2.0, 2.0), 0.0, 1e-12));  // u > 1 clamped
        // 13-ct base clip: K12/u=1/12 -> 13*0.840278 = 10.92 ct -> floor lot 10 ct; K8/u=1/8 -> 13*0.765625 = 9.95 ct
        // -> 9 ct.  High-u: u=0.5 -> 13*0.25 = 3.25 ct -> 3 ct; u=0.8 -> 0.52 ct -> floor 0 -> min-lot 1 ct.
        assert(iteration::clip_taper_quantity(130'000'000, 1.0 / 12.0, 2.0, 1e7, 10'000'000) == 100'000'000);
        assert(iteration::clip_taper_quantity(130'000'000, 1.0 / 8.0, 2.0, 1e7, 10'000'000) == 90'000'000);
        assert(iteration::clip_taper_quantity(130'000'000, 0.5, 2.0, 1e7, 10'000'000) == 30'000'000);
        assert(iteration::clip_taper_quantity(130'000'000, 0.8, 2.0, 1e7, 10'000'000) == 10'000'000);
        // m_floor = min_lot/base_clip: at a 13-ct clip 1/13 = 0.077 (binds at u > 0.723), at 12 ct 1/12 = 0.083 (u >
        // 0.711), at the old75 2-ct clip 1/2 = 0.50 (u > 0.293).  The floor is one lot and never above the base clip.
        assert(iteration::clip_taper_quantity(130'000'000, 0.72, 2.0, 1e7, 10'000'000) == 10'000'000);
        assert(iteration::clip_taper_quantity(120'000'000, 0.72, 2.0, 1e7, 10'000'000) == 10'000'000);
        assert(iteration::clip_taper_quantity(20'000'000, 0.40, 2.0, 1e7, 10'000'000) == 10'000'000);
        // Zero stays zero; a quantity already below the minimum is not raised above itself.
        assert(iteration::clip_taper_quantity(0, 0.5, 2.0, 1e7, 10'000'000) == 0);
        assert(iteration::clip_taper_quantity(5'000'000, 0.5, 2.0, 1e7, 10'000'000) == 5'000'000);
    }

    // -------------------------------------------------------------------------------------------------
    // 4. I3 pure arithmetic: s, L_eff/C_eff rounding, bounds, only-tightens and the no-deadlock guards.
    // -------------------------------------------------------------------------------------------------
    {
        assert(near(iteration::dyn_scale_from_rv15(25.94, 25.94, 0.25, 2.0), 1.0, 1e-12));
        assert(near(iteration::dyn_scale_from_rv15(34.95, 25.94, 0.25, 2.0), 0.74220, 1e-4));
        assert(near(iteration::dyn_scale_from_rv15(57.2, 25.94, 0.25, 2.0), 0.45350, 1e-4));
        assert(near(iteration::dyn_scale_from_rv15(15.0, 25.94, 0.25, 2.0), 1.72933, 1e-4));
        assert(near(iteration::dyn_scale_from_rv15(103.76, 25.94, 0.25, 2.0), 0.25, 1e-3));  // floor binds
        assert(near(iteration::dyn_scale_from_rv15(200.0, 25.94, 0.25, 2.0), 0.25, 1e-12));  // never below the floor
        assert(near(iteration::dyn_scale_from_rv15(0.0, 25.94, 0.25, 2.0), 1.0, 1e-12));     // warm-up: no change
        // L_eff contracts: 50 * s -> 50 / 37 / 23 / 13; never above L0; never below 1.
        assert(iteration::dyn_contracts(50, iteration::dyn_scale_from_rv15(25.94, 25.94, 0.25, 2.0)) == 50);
        assert(iteration::dyn_contracts(50, iteration::dyn_scale_from_rv15(34.95, 25.94, 0.25, 2.0)) == 37);
        assert(iteration::dyn_contracts(50, iteration::dyn_scale_from_rv15(57.2, 25.94, 0.25, 2.0)) == 23);
        assert(iteration::dyn_contracts(50, iteration::dyn_scale_from_rv15(103.76, 25.94, 0.25, 2.0)) == 13);
        assert(iteration::dyn_contracts(50, 2.0) == 50);  // hi=2.0 never loosens: min(L0) binds
        assert(iteration::dyn_contracts(50, 1.0) == 50);
        assert(iteration::dyn_contracts(2, 0.0) == 1);    // a zero scale still leaves one contract, not a dead lock
        // DNA: L0 = C0 = 147 (no skew_limit: the dyn-off comfort is the inventory cap) -> 109/109 at s=0.742,
        // 67/67 at s=0.453, 37/37 at s=0.25; unchanged at 147/147 for s >= 1; at s=0.5 -> 74 (73.5 rounds half up).
        const double s_mid = iteration::dyn_scale_from_rv15(34.95, 25.94, 0.25, 2.0);
        assert(iteration::dyn_contracts(147, s_mid) == 109);
        assert(iteration::dyn_contracts(147, s_mid) == 109);
        assert(iteration::dyn_contracts(147, 1.0) == 147);
        assert(iteration::dyn_contracts(147, 1.206) == 147);  // s > 1: min(C0) binds, never loosens
        assert(iteration::dyn_contracts(147, 0.5) == 74);
        assert(iteration::dyn_contracts(147, iteration::dyn_scale_from_rv15(57.2, 25.94, 0.25, 2.0)) == 67);
        assert(iteration::dyn_contracts(147, 0.25) == 37);
        // UP: L0 = C0 = 50 -> 37/37 at s=0.742 (same as L_eff); NES keeps C0 = 50 with L0 = 19 (below).
        // NES: L0 19, C0 50 (its skew_limit) -> 14/37 at s=0.742; 9/23 at s=0.453; 5/13 at s=0.25.
        const double s_hi = iteration::dyn_scale_from_rv15(57.2, 25.94, 0.25, 2.0);
        assert(iteration::dyn_contracts(19, s_mid) == 14);
        assert(iteration::dyn_contracts(19, s_hi) == 9);
        assert(iteration::dyn_contracts(19, 0.25) == 5);
        assert(iteration::dyn_contracts(50, s_hi) == 23);
        // Monotone: a higher rv15 never raises L_eff (no boundary jump against the vol direction).
        int prev = 1000;
        for (double rv = 5.0; rv <= 200.0; rv += 0.5)
        {
            const int leff = static_cast<int>(iteration::dyn_contracts(50, iteration::dyn_scale_from_rv15(rv, 25.94, 0.25, 2.0)));
            assert(leff <= prev);
            assert(leff >= 13 && leff <= 50);
            prev = leff;
        }
    }

    // -------------------------------------------------------------------------------------------------
    // 5. ShadowState accessors the policy reads: sigma_short, rv15 (15-min warm-up), mid and the queue at a
    //    tick-grid quote price (with the nearest-level fallback).
    // -------------------------------------------------------------------------------------------------
    {
        ShadowState shadow(false, kTick, static_cast<double>(kContract));
        assert(!shadow.has_sigma_short(kSym));
        assert(shadow.sigma_short_bps(kSym) == 0.0);
        assert(shadow.rv15_bps_min(kSym) == 0.0);
        // 1 s mid returns of about +/-2.1 bps: rv15 is warmed only after 900 one-second slots (15 min).
        for (int i = 0; i <= 905; ++i)
        {
            const double mid = (i % 2 == 0) ? 0.04775 : 0.04765;
            feed_depth(shadow, mid - kTick / 2.0, mid + kTick / 2.0, 5'000'000 + static_cast<uint64_t>(i) * 1000,
                       20.0, 15.0);
            if (i == 899) assert(shadow.rv15_bps_min(kSym) == 0.0);  // 900 calls = 899 slots: still warming
        }
        // One tick at 0.0477 is 21 bps: the 1 s returns are log(0.04765/0.04775)*1e4 = -20.96 bps, so sigma_short
        // is about 21 bps/sqrt(s) and rv15 = 20.96*sqrt(60) = 162.4 bps/sqrt(min) once the 900-slot window is full.
        assert(shadow.has_sigma_short(kSym));
        assert(shadow.sigma_short_bps(kSym) > 18.0 && shadow.sigma_short_bps(kSym) < 23.0);
        assert(shadow.rv15_bps_min(kSym) > 150.0 && shadow.rv15_bps_min(kSym) < 175.0);
        assert(near(shadow.mid_price(kSym), 0.04765, 0.001));
        // q at a grid price: the displayed external queue in contracts; at an off-grid price the nearest level within
        // two ticks is used, so the diagnostic is not blind to a half-tick fair.  One more book at 0.0477/0.0478.
        feed_depth(shadow, 0.0477, 0.0478, 6'000'000, 20.0, 15.0);
        assert(near(shadow.mid_price(kSym), 0.04775, 1e-9));
        assert(near(shadow.queue_ahead_contracts(kSym, Side::Buy, 0.0477), 20.0, 1e-9));
        assert(near(shadow.queue_ahead_contracts(kSym, Side::Sell, 0.0478), 15.0, 1e-9));
        assert(near(shadow.queue_ahead_contracts(kSym, Side::Buy, 0.0478), 20.0, 1e-9));  // fallback: -1 tick level
        assert(shadow.queue_ahead_contracts("OTHER", Side::Buy, 0.0477) == 0.0);
    }

    // -------------------------------------------------------------------------------------------------
    // 6. The strategy's actual quotes.
    // -------------------------------------------------------------------------------------------------
    {
        // 6a. Off path: policy all off gives the same orders as the default configuration.
        {
            L2MarketMakerBaseConfig a = okx_config();
            L2MarketMakerBaseConfig b = okx_config();
            L2MarketMakerBase plain(a);
            L2MarketMakerBase policy_off(b);
            const auto view = make_view(0.0455, 0.0456, 6'000'000);
            const auto oa = plain.on_l2_market_view(view);
            const auto ob = policy_off.on_l2_market_view(view);
            assert(oa.size() == 2 && ob.size() == 2);
            for (std::size_t i = 0; i < oa.size(); ++i)
            {
                assert(oa[i].side == ob[i].side);
                assert(near(oa[i].price, ob[i].price));
                assert(oa[i].quantity == ob[i].quantity);
            }
        }

        // 6b. I1 TargetNotional size: 4.555 USD -> 10 ct at 0.04555, 3 ct at 0.144, 20 ct at 0.0228; clip untouched.
        {
            L2MarketMakerBaseConfig c = okx_config();
            c.policy.target_notional_usd = 4.555;
            L2MarketMakerBase s(c);
            {
                const auto orders = s.on_l2_market_view(make_view(0.0455, 0.0456, 6'000'000));
                assert(orders.size() == 2);
                assert(orders[0].quantity == 10 * kContract);
                assert(orders[1].quantity == 10 * kContract);
            }
            {
                const auto orders = s.on_l2_market_view(make_view(0.1439, 0.1441, 6'001'000));
                assert(orders.size() == 2);
                assert(orders[0].quantity == 3 * kContract);
            }
            {
                const auto orders = s.on_l2_market_view(make_view(0.0227, 0.0229, 6'002'000));
                assert(orders.size() == 2);
                assert(orders[0].quantity == 20 * kContract);
            }
        }

        // 6c. I1 delta0-spread: current tick 21.9 -> 3 ticks; old tick 5.8 -> 4 ticks.  The shadow's own sigma supplies
        // the risk term; the base spread in the config (1 tick here) is replaced only when the flag is on.
        {
            ShadowState shadow(false, kTick, static_cast<double>(kContract));
            warm_sigma(shadow, 0.0477, 0.0476);
            L2MarketMakerBaseConfig c = okx_config();
            c.quote.base_spread = kTick;  // 1 tick, so the policy's 3 ticks are visibly the policy's
            c.policy.delta0_spread = true;
            L2MarketMakerBase s(c);
            s.set_shadow_state(&shadow);
            const auto view = make_view(0.0477, 0.0478, 6'000'000);
            const double mid = 0.5 * (view.top.bid_price + view.top.ask_price);
            const double tick_bps = iteration::tick_bps_at(kTick, mid);
            const int expected_ticks = iteration::delta0_ticks(tick_bps, shadow.sigma_short_bps(kSym));
            assert(expected_ticks == 3);
            const auto orders = s.on_l2_market_view(view);
            assert(orders.size() == 2);
            const double bid_px = std::floor((mid - expected_ticks * kTick) / kTick + 1e-9) * kTick;
            const double ask_px = std::ceil((mid + expected_ticks * kTick) / kTick - 1e-9) * kTick;
            assert(near(orders[0].price, bid_px, 1e-9));
            assert(near(orders[1].price, ask_px, 1e-9));

            // The old 5.8 bps tick: floor AS binds and the same formula asks for 4 ticks (the old fixed 3 was tight).
            ShadowState old_shadow(false, kTick, static_cast<double>(kContract));
            warm_sigma(old_shadow, 0.1719, 0.1718, 2'000'000);
            L2MarketMakerBase old_s(c);
            old_s.set_shadow_state(&old_shadow);
            const auto old_view = make_view(0.1719, 0.1720, 6'000'000);
            const double old_mid = 0.5 * (old_view.top.bid_price + old_view.top.ask_price);
            const double old_tick_bps = iteration::tick_bps_at(kTick, old_mid);
            const int old_expected = iteration::delta0_ticks(old_tick_bps, old_shadow.sigma_short_bps(kSym));
            assert(old_expected == 4);
            const auto old_orders = old_s.on_l2_market_view(old_view);
            assert(old_orders.size() == 2);
            const double old_bid = std::floor((old_mid - old_expected * kTick) / kTick + 1e-9) * kTick;
            const double old_ask = std::ceil((old_mid + old_expected * kTick) / kTick - 1e-9) * kTick;
            assert(near(old_orders[0].price, old_bid, 1e-9));
            assert(near(old_orders[1].price, old_ask, 1e-9));
        }

        // 6c2. Owner P1 (2026-12-20) merged rule at the strategy: target-notional clip, the thin-book own-share cap
        // on the rolling-median queue q_med, the room lock on the adding side only, the q_med warm-up/fallback, the
        // thin cap below the venue minimum, and the off/target-notional-only paths unchanged.
        {
            // A deep book: 1000 ct at the base bid (0.0452) and 1000 ct at the base ask (0.0459); touch 0.0455/0.0456.
            auto deep_book = [&](ShadowState& sh, uint64_t ts, double bid_q, double ask_q) {
                ExternalLevel bids[] = {lvl(0.0455, 50.0), lvl(0.0454, 60.0), lvl(0.0453, 70.0), lvl(0.0452, bid_q),
                                        lvl(0.0451, 90.0)};
                ExternalLevel asks[] = {lvl(0.0456, 50.0), lvl(0.0457, 30.0), lvl(0.0458, 30.0), lvl(0.0459, ask_q),
                                        lvl(0.0460, 30.0)};
                sh.on_l2_depth(kSym, bids, 5, asks, 5, ts);
            };
            auto find_side = [](const std::vector<StrategyOrder>& orders, Side side) -> const StrategyOrder* {
                for (const auto& o : orders)
                    if (o.side == side) return &o;
                return nullptr;
            };
            auto p1_config = [&](double usd, double s_max, double window_sec = 60.0) {
                L2MarketMakerBaseConfig c = okx_config();
                c.policy.target_notional_usd = usd;
                c.policy.own_share_cap = s_max;
                c.policy.q_med_window_sec = window_sec;
                return c;
            };
            // 3 views 31 s apart: the q_med estimator warms on the third (>=3 samples and >= W/2 = 30 s).
            const uint64_t t1 = 6'031'000, t2 = 6'062'000;

            // (a) S_MAX*q_med binds: target 8 USD -> 18 ct; 4% of 80 ct = 3 ct (bid) and 4% of 30 ct = 1 ct (ask).
            {
                ShadowState sh(false, kTick, static_cast<double>(kContract));
                deep_book(sh, 6'000'000, 80.0, 30.0);
                L2MarketMakerBase s(p1_config(8.0, 0.04));
                s.set_shadow_state(&sh);
                const auto v = make_view(0.0455, 0.0456, 6'000'000);
                (void)s.on_l2_market_view(v);
                (void)s.on_l2_market_view(make_view(0.0455, 0.0456, t1 - 21'000));
                const auto orders = s.on_l2_market_view(make_view(0.0455, 0.0456, t1));
                assert(orders.size() == 2);
                const StrategyOrder* b = find_side(orders, Side::Buy);
                const StrategyOrder* a = find_side(orders, Side::Sell);
                assert(b != nullptr && a != nullptr);
                assert(b->quantity == 3 * kContract);
                assert(a->quantity == 1 * kContract);
            }
            // (b) q_med uses the rolling median, not the instantaneous q: samples 30, 30, 900 (bid) -> median 30 ->
            // 4% * 30 = 1 ct, where the instantaneous 900 would have allowed 18 ct.  The ask is 30 throughout -> 1 ct.
            {
                ShadowState sh(false, kTick, static_cast<double>(kContract));
                deep_book(sh, 6'000'000, 30.0, 30.0);
                L2MarketMakerBase s(p1_config(8.0, 0.04));
                s.set_shadow_state(&sh);
                (void)s.on_l2_market_view(make_view(0.0455, 0.0456, 6'000'000));
                deep_book(sh, t1 - 21'000, 30.0, 30.0);
                (void)s.on_l2_market_view(make_view(0.0455, 0.0456, t1 - 21'000));
                deep_book(sh, t1, 900.0, 30.0);
                const auto orders = s.on_l2_market_view(make_view(0.0455, 0.0456, t1));
                assert(orders.size() == 2);
                assert(find_side(orders, Side::Buy)->quantity == 1 * kContract);  // median 30, not instant 900
                assert(find_side(orders, Side::Sell)->quantity == 1 * kContract);
            }
            // (c) Deep book: 4% * 1000 = 40 > 18 -> the target-notional clip 18 ct both sides (cap not bound).
            {
                ShadowState sh(false, kTick, static_cast<double>(kContract));
                deep_book(sh, 6'000'000, 1000.0, 1000.0);
                L2MarketMakerBase s(p1_config(8.0, 0.04));
                s.set_shadow_state(&sh);
                (void)s.on_l2_market_view(make_view(0.0455, 0.0456, 6'000'000));
                (void)s.on_l2_market_view(make_view(0.0455, 0.0456, t1 - 21'000));
                const auto orders = s.on_l2_market_view(make_view(0.0455, 0.0456, t1));
                assert(orders.size() == 2);
                assert(find_side(orders, Side::Buy)->quantity == 18 * kContract);
                assert(find_side(orders, Side::Sell)->quantity == 18 * kContract);
            }
            // (d) Room lock: L0 = 20 ct, long 17 ct -> room 3 ct; target 18, share cap 40 -> buy (adding) 3 ct,
            // sell (reducing) 18 ct.  Short 17 ct mirrors it: sell 3, buy 18.  Flat: room 20 >= 18 -> 18/18.
            {
                ShadowState sh(false, kTick, static_cast<double>(kContract));
                deep_book(sh, 6'000'000, 1000.0, 1000.0);
                L2MarketMakerBaseConfig c = p1_config(8.0, 0.04);
                c.risk.inventory_limit = 20 * static_cast<int64_t>(kContract);
                L2MarketMakerBase s(c);
                s.set_shadow_state(&sh);
                auto warm = [&](int64_t pos) {
                    s.sync_position(pos);
                    (void)s.on_l2_market_view(make_view(0.0455, 0.0456, 6'000'000));
                    (void)s.on_l2_market_view(make_view(0.0455, 0.0456, t1 - 21'000));
                    return s.on_l2_market_view(make_view(0.0455, 0.0456, t1));
                };
                auto flat = warm(0);
                assert(flat.size() == 2);
                assert(find_side(flat, Side::Buy)->quantity == 18 * kContract);
                assert(find_side(flat, Side::Sell)->quantity == 18 * kContract);
                auto long_orders = warm(17 * static_cast<int64_t>(kContract));
                assert(long_orders.size() == 2);
                assert(find_side(long_orders, Side::Buy)->quantity == 3 * kContract);   // room 3
                assert(find_side(long_orders, Side::Sell)->quantity == 18 * kContract); // reduce, no lock
                auto short_orders = warm(-17 * static_cast<int64_t>(kContract));
                assert(short_orders.size() == 2);
                assert(find_side(short_orders, Side::Sell)->quantity == 3 * kContract);
                assert(find_side(short_orders, Side::Buy)->quantity == 18 * kContract);
                // Room below the venue minimum: L0 20 ct, long 19.5 ct -> room 0.5 -> 0 ct, so the adding buy is not
                // quoted while the reducing sell keeps its 18 ct.
                auto near_cap = warm(static_cast<int64_t>(19.5 * static_cast<double>(kContract)));
                assert(near_cap.size() == 1);
                assert(find_side(near_cap, Side::Buy) == nullptr);
                assert(find_side(near_cap, Side::Sell)->quantity == 18 * kContract);
            }
            // (e) q_med = 0 (the base levels are empty; a one-level book three ticks away): the share cap falls back
            // to inactive; the clip is min(target, room): 18/18 without room, 10/10 with L0 = 10 ct.
            {
                ShadowState sh(false, kTick, static_cast<double>(kContract));
                ExternalLevel b0[] = {lvl(0.0455, 50.0)};
                ExternalLevel a0[] = {lvl(0.0456, 50.0)};
                sh.on_l2_depth(kSym, b0, 1, a0, 1, 6'000'000);
                L2MarketMakerBaseConfig c = p1_config(8.0, 0.04);
                L2MarketMakerBase s(c);
                s.set_shadow_state(&sh);
                const auto v = make_view(0.0455, 0.0456, 6'000'000);
                assert(s.on_l2_market_view(v).size() == 2);
                assert(s.on_l2_market_view(make_view(0.0455, 0.0456, t1 - 21'000)).size() == 2);
                const auto orders = s.on_l2_market_view(make_view(0.0455, 0.0456, t1));
                // On the third view the window is warm but its median (0) still leaves the cap inactive.
                assert(orders.size() == 2);
                assert(find_side(orders, Side::Buy)->quantity == 18 * kContract);
                assert(find_side(orders, Side::Sell)->quantity == 18 * kContract);
                L2MarketMakerBaseConfig c10 = p1_config(8.0, 0.04);
                c10.risk.inventory_limit = 10 * static_cast<int64_t>(kContract);
                L2MarketMakerBase s10(c10);
                s10.set_shadow_state(&sh);
                const auto o10 = s10.on_l2_market_view(make_view(0.0455, 0.0456, 6'000'000));
                assert(o10.size() == 2);
                assert(find_side(o10, Side::Buy)->quantity == 10 * kContract);
                assert(find_side(o10, Side::Sell)->quantity == 10 * kContract);
            }
            // (f) Thin-book cap below the venue minimum: q_med 10 ct, 4% -> 0.4 ct -> floor 0 -> both sides silent.
            {
                ShadowState sh(false, kTick, static_cast<double>(kContract));
                deep_book(sh, 6'000'000, 10.0, 10.0);
                L2MarketMakerBase s(p1_config(8.0, 0.04));
                s.set_shadow_state(&sh);
                assert(s.on_l2_market_view(make_view(0.0455, 0.0456, 6'000'000)).empty());
                assert(s.on_l2_market_view(make_view(0.0455, 0.0456, t1 - 21'000)).empty());
                assert(s.on_l2_market_view(make_view(0.0455, 0.0456, t1)).empty());
            }
            // (g) Off path: fixed 10 ct.  Target-notional alone: 4.55 USD -> 10 ct at 0.04555, and the room lock is
            // NOT applied without --own-share-cap (L0 = 20 ct, long 17 ct -> still 10/10), so I1 equivalence stands.
            {
                L2MarketMakerBaseConfig off = okx_config();
                ShadowState sh(false, kTick, static_cast<double>(kContract));
                deep_book(sh, 6'000'000, 1000.0, 1000.0);
                L2MarketMakerBase s_off(off);
                s_off.set_shadow_state(&sh);
                const auto o_off = s_off.on_l2_market_view(make_view(0.0455, 0.0456, 6'000'000));
                assert(o_off.size() == 2);
                assert(find_side(o_off, Side::Buy)->quantity == 10 * kContract);
                assert(find_side(o_off, Side::Sell)->quantity == 10 * kContract);

                L2MarketMakerBaseConfig only = okx_config();
                only.policy.target_notional_usd = 4.55;
                only.risk.inventory_limit = 20 * static_cast<int64_t>(kContract);
                L2MarketMakerBase s_only(only);
                s_only.set_shadow_state(&sh);
                s_only.sync_position(17 * static_cast<int64_t>(kContract));  // room 3 ct, but the lock needs the cap
                auto o_only = s_only.on_l2_market_view(make_view(0.0455, 0.0456, 6'000'000));
                assert(o_only.size() == 2);
                assert(find_side(o_only, Side::Buy)->quantity == 10 * kContract);
                assert(find_side(o_only, Side::Sell)->quantity == 10 * kContract);
                L2MarketMakerBaseConfig big = okx_config();
                big.policy.target_notional_usd = 8.0;
                L2MarketMakerBase s_big(big);
                s_big.set_shadow_state(&sh);
                const auto o_big = s_big.on_l2_market_view(make_view(0.0455, 0.0456, 6'000'000));
                assert(o_big.size() == 2);
                assert(find_side(o_big, Side::Buy)->quantity == 18 * kContract);
                assert(find_side(o_big, Side::Sell)->quantity == 18 * kContract);
            }

            // (h) Room lock at the strategy (owner P1 fix): the room is split across the orders the view sends per
            // adding side (1 primary + extra_layers), so the total new add cannot cross L0; the helper (3c) pins the
            // working-set netting, partial fills and cancel release.  Here the real sequence: new quotes are only sent
            // when the working set is empty, so the layer split and the reduce side's exemption are what the orders
            // show; a partial fill and cancels drive the next room.
            {
                ShadowState sh(false, kTick, static_cast<double>(kContract));
                deep_book(sh, 6'000'000, 1000.0, 1000.0);
                L2MarketMakerBaseConfig c = p1_config(16.0, 0.04);
                c.risk.inventory_limit = 69 * static_cast<int64_t>(kContract);
                c.quote.extra_layers = 1;  // c10's shape: 1 primary + 1 extra layer each side
                L2MarketMakerBase s(c);
                s.set_shadow_state(&sh);
                auto view = [&](uint64_t ts) { return make_view(0.0455, 0.0456, ts); };
                auto submit = [&](const StrategyOrder& o, uint64_t id) {
                    StrategyOrder copy = o;
                    copy.order_id = id;
                    s.on_order_submitted(copy);
                };
                auto fill = [&](uint64_t id, Side side, double ct, uint64_t ts) {
                    s.on_order_update(ExecutionReport{
                        .order_id = id, .side = side == Side::Buy ? exchange::Side::Buy : exchange::Side::Sell,
                        .exec_type = ExecType::Trade, .symbol = kSym, .price = 0.04555,
                        .quantity = static_cast<uint64_t>(std::llround(ct * static_cast<double>(kContract))), .ts = ts,
                        .owner = "MarketMaker"});
                };
                auto cancel = [&](uint64_t id, Side side, uint64_t ts) {
                    s.on_order_update(ExecutionReport{
                        .order_id = id, .side = side == Side::Buy ? exchange::Side::Buy : exchange::Side::Sell,
                        .exec_type = ExecType::Cancelled, .symbol = kSym, .price = 0.04555, .quantity = 0, .ts = ts,
                        .owner = "MarketMaker"});
                };
                auto side_qtys = [&](const std::vector<StrategyOrder>& os, Side side) {
                    std::vector<uint64_t> q;
                    for (const auto& o : os)
                        if (o.side == side) q.push_back(o.quantity);
                    return q;
                };
                // Warm the q_med window (3 views; nothing submitted, so the working set stays empty).
                s.sync_position(0);
                (void)s.on_l2_market_view(view(6'000'000));
                (void)s.on_l2_market_view(view(t1 - 21'000));
                const auto v1 = s.on_l2_market_view(view(t1));
                // Flat, room 69, target 35, two orders/side: per-order room floor(69/2)=34 -> 2 x 34 each side
                // (68 <= 69; the old lock sent 2 x 35 = 70 and could reach 70+ on one side).
                auto b1 = side_qtys(v1, Side::Buy);
                auto s1 = side_qtys(v1, Side::Sell);
                assert(b1.size() == 2 && s1.size() == 2);
                assert(b1[0] == 34 * kContract && b1[1] == 34 * kContract);
                assert(s1[0] == 34 * kContract && s1[1] == 34 * kContract);
                // Submit both buy orders: the working set holds 68 ct; the next view sends no new quotes (the engine
                // only requotes when the working set is empty) -- pending/resting nets out.
                submit(v1[0], 501);
                submit(v1[1], 502);
                assert(s.on_l2_market_view(view(t2)).empty());
                // Partial fill of 501: 20 ct fills -> position 20, 501 left 14; working buy 14 + 34 = 48.
                fill(501, Side::Buy, 20.0, t2 + 1'000);
                // Cancel both buys: working set empty, position 20 -> room 49, per-order floor(49/2)=24: buys 2 x 24
                // (48 <= 49), sells (reduce, no lock) 2 x 35.
                cancel(501, Side::Buy, t2 + 2'000);
                cancel(502, Side::Buy, t2 + 2'100);
                const auto v3 = s.on_l2_market_view(view(t2 + 4'000));
                auto b3 = side_qtys(v3, Side::Buy);
                auto s3 = side_qtys(v3, Side::Sell);
                assert(b3.size() == 2 && s3.size() == 2);
                assert(b3[0] == 24 * kContract && b3[1] == 24 * kContract);
                assert(s3[0] == 35 * kContract && s3[1] == 35 * kContract);
                // Near cap: long 60, no working -> room 9, per-order floor(9/2)=4: buys 2 x 4 (8 <= 9), sells 2 x 35
                // (reduce never blocked; old lock sent 2 x 9 = 18 and could reach 78).
                s.sync_position(60 * static_cast<int64_t>(kContract));
                const auto v4 = s.on_l2_market_view(view(t2 + 8'000));
                auto b4 = side_qtys(v4, Side::Buy);
                auto s4 = side_qtys(v4, Side::Sell);
                assert(b4.size() == 2 && s4.size() == 2);
                assert(b4[0] == 4 * kContract && b4[1] == 4 * kContract);
                assert(s4[0] == 35 * kContract && s4[1] == 35 * kContract);
                // Near cap at two orders: long 68 -> room 1, per-order floor(1/2)=0: the adding buy is silent; the
                // reducing sells still quote 2 x 35.  At the cap (69) the same.
                s.sync_position(68 * static_cast<int64_t>(kContract));
                const auto v5 = s.on_l2_market_view(view(t2 + 10'000));
                assert(side_qtys(v5, Side::Buy).empty());
                auto s5 = side_qtys(v5, Side::Sell);
                assert(s5.size() == 2 && s5[0] == 35 * kContract && s5[1] == 35 * kContract);
                s.sync_position(69 * static_cast<int64_t>(kContract));
                const auto v6 = s.on_l2_market_view(view(t2 + 12'000));
                assert(side_qtys(v6, Side::Buy).empty());
                assert(side_qtys(v6, Side::Sell).size() == 2);

                // One order per side (extra_layers 0): the owner's room formula is exact -- flat 35/35; long 60 ->
                // room 9 -> buy 9, sell 35; long 69 -> buy silent, sell 35.
                L2MarketMakerBaseConfig c0 = p1_config(16.0, 0.04);
                c0.risk.inventory_limit = 69 * static_cast<int64_t>(kContract);
                L2MarketMakerBase s0(c0);
                s0.set_shadow_state(&sh);
                s0.sync_position(0);
                const auto o1 = s0.on_l2_market_view(view(6'000'000));
                auto ob1 = side_qtys(o1, Side::Buy);
                auto os1 = side_qtys(o1, Side::Sell);
                assert(ob1.size() == 1 && os1.size() == 1);
                assert(ob1[0] == 35 * kContract && os1[0] == 35 * kContract);
                s0.sync_position(60 * static_cast<int64_t>(kContract));
                const auto o2 = s0.on_l2_market_view(view(t2 + 4'000));
                assert(side_qtys(o2, Side::Buy).size() == 1 && side_qtys(o2, Side::Buy)[0] == 9 * kContract);
                assert(side_qtys(o2, Side::Sell).size() == 1 && side_qtys(o2, Side::Sell)[0] == 35 * kContract);
                s0.sync_position(69 * static_cast<int64_t>(kContract));
                const auto o3 = s0.on_l2_market_view(view(t2 + 6'000));
                assert(side_qtys(o3, Side::Buy).empty());
                assert(side_qtys(o3, Side::Sell).size() == 1 && side_qtys(o3, Side::Sell)[0] == 35 * kContract);
            }
        }

        // 6c3. Owner P1 skew curve at the strategy: the inventory shift reads f(u) instead of u; linear is the
        // recorded arithmetic (identical), convex gives less at u = 0.5 (0.25 / 0.125), stepped gives none below the
        // knee and a steeper linear segment above.  L0 = 20 ct, position 10 ct (u = 0.5), base spread 10 ticks,
        // fair 0.04555: linear shift 0.0005 -> bid 0.0440 / ask 0.0461; convex p=2 (shift 0.00025) -> 0.0442 / 0.0463
        // (the 0.04430 boundary floors to 0.0442 in binary floating, the same floor the engine uses); p=3 -> 0.0444 /
        // 0.0465; stepped K=0.5 -> 0.0445 / 0.0466; K=0.25 -> 0.0442 / 0.0463; flat -> 0.0445 / 0.0466.
        {
            auto skew_config = [&](double power, double knee) {
                L2MarketMakerBaseConfig c = okx_config();
                c.risk.inventory_limit = 20 * static_cast<int64_t>(kContract);
                c.quote.order_size = 10 * kContract;
                c.quote.min_order_quantity = 10 * kContract;
                c.quote.base_spread = 10 * kTick;
                c.policy.skew_power = power;
                c.policy.skew_knee_frac = knee;
                return c;
            };
            auto skew_prices = [&](iteration::SkewCurve curve, double power, double knee, int64_t pos_ct) {
                L2MarketMakerBaseConfig c = skew_config(power, knee);
                c.policy.skew_curve = curve;
                L2MarketMakerBase s(c);
                s.sync_position(pos_ct * static_cast<int64_t>(kContract));
                const auto orders = s.on_l2_market_view(make_view(0.0455, 0.0456, 6'000'000));
                assert(orders.size() == 2);
                return std::pair<double, double>{orders[0].price, orders[1].price};
            };
            const auto lin = skew_prices(iteration::SkewCurve::Linear, 2.0, 0.5, 10);
            assert(near(lin.first, 0.0440, 1e-9) && near(lin.second, 0.0461, 1e-9));
            const auto cv2 = skew_prices(iteration::SkewCurve::Convex, 2.0, 0.5, 10);
            assert(near(cv2.first, 0.0442, 1e-9) && near(cv2.second, 0.0463, 1e-9));
            const auto cv3 = skew_prices(iteration::SkewCurve::Convex, 3.0, 0.5, 10);
            assert(near(cv3.first, 0.0444, 1e-9) && near(cv3.second, 0.0465, 1e-9));
            const auto st5 = skew_prices(iteration::SkewCurve::Stepped, 2.0, 0.5, 10);
            assert(near(st5.first, 0.0445, 1e-9) && near(st5.second, 0.0466, 1e-9));
            const auto st25 = skew_prices(iteration::SkewCurve::Stepped, 2.0, 0.25, 10);
            assert(near(st25.first, 0.0442, 1e-9) && near(st25.second, 0.0463, 1e-9));
            // Flat (u = 0): every curve is the linear zero-skew quote.
            for (auto curve : {iteration::SkewCurve::Linear, iteration::SkewCurve::Convex, iteration::SkewCurve::Stepped})
            {
                const auto flat = skew_prices(curve, 2.0, 0.5, 0);
                assert(near(flat.first, 0.0445, 1e-9) && near(flat.second, 0.0466, 1e-9));
            }
            // Short 10 ct (u = -0.5): the curve is odd -- convex f=-0.25, shift -0.00025: bid 0.0448 / ask 0.0468;
            // linear f=-0.5, shift -0.0005: bid 0.0450 / ask 0.0471.
            const auto short_cv = skew_prices(iteration::SkewCurve::Convex, 2.0, 0.5, -10);
            assert(near(short_cv.first, 0.0448, 1e-9) && near(short_cv.second, 0.0468, 1e-9));
            const auto short_lin = skew_prices(iteration::SkewCurve::Linear, 2.0, 0.5, -10);
            assert(near(short_lin.first, 0.0450, 1e-9) && near(short_lin.second, 0.0471, 1e-9));
        }

        // 6c3. Chain 1 USD-ized cap at the strategy (replay-only, default off; --usd-cap-k=K): anchor quote
        // equivalence at P=0.0344/K=4 (50 ct cap, 13 ct clip == the contract-base target-notional quote), the cap
        // recomputed from the view mid, room-lock enforcement so |position| cannot pass L0_ct(P), and the A-S
        // comfort following the effective cap unless --skew-limit decouples it.
        {
            const auto side_qty = [](const std::vector<StrategyOrder>& orders, Side side) -> uint64_t {
                for (const auto& o : orders)
                    if (o.side == side) return o.quantity;
                return 0;
            };
            const auto side_price = [](const std::vector<StrategyOrder>& orders, Side side) -> double {
                for (const auto& o : orders)
                    if (o.side == side) return o.price;
                return 0.0;
            };
            // (a) Anchor equivalence on the flat quote: K=4/N0=4.30 at P=0.0344 -> L0=50 ct, clip 13 ct; the
            // target-notional contract-base config (50 ct cap, same N0, no USD cap) produces the same two orders.
            {
                L2MarketMakerBaseConfig usd = okx_config();
                usd.policy.target_notional_usd = 4.30;
                usd.policy.usd_cap_k = 4.0;
                L2MarketMakerBase s(usd);
                const auto orders = s.on_l2_market_view(make_view(0.0343, 0.0345, 8'000'000));
                assert(orders.size() == 2u);
                assert(side_qty(orders, Side::Buy) == 13 * kContract);
                assert(side_qty(orders, Side::Sell) == 13 * kContract);
                L2MarketMakerBaseConfig base = okx_config();  // 50 ct contract cap, target-notional only
                base.policy.target_notional_usd = 4.30;
                L2MarketMakerBase b(base);
                const auto base_orders = b.on_l2_market_view(make_view(0.0343, 0.0345, 8'000'000));
                assert(base_orders.size() == orders.size());
                for (std::size_t i = 0; i < orders.size(); ++i)
                {
                    assert(orders[i].side == base_orders[i].side);
                    assert(near(orders[i].price, base_orders[i].price, 1e-12));
                    assert(orders[i].quantity == base_orders[i].quantity);
                }
            }
            // (b) The cap is recomputed from each view's own mid: at position 45 ct, P=0.0344 -> L0=50, room 5 ->
            // the adding buy clips to 5 ct; at P=0.036 -> L0=47, room 2 -> 2 ct. The closing sell is never locked.
            {
                auto with_position = [&](int64_t pos_ct, double bid, double ask, uint64_t ts) {
                    L2MarketMakerBaseConfig c = okx_config();
                    c.policy.target_notional_usd = 4.30;
                    c.policy.usd_cap_k = 4.0;
                    L2MarketMakerBase s(c);
                    (void)s.on_l2_market_view(make_view(bid, ask, ts - 1000));
                    s.on_order_submitted(StrategyOrder{Side::Buy, kSym, 0.034,
                                                       static_cast<uint64_t>(pos_ct) * kContract, 900});
                    s.on_order_update(ExecutionReport{
                        .order_id = 900,
                        .side = exchange::Side::Buy,
                        .exec_type = ExecType::Trade,
                        .symbol = kSym,
                        .price = 0.034,
                        .quantity = static_cast<uint64_t>(pos_ct) * kContract,
                        .owner = "MarketMaker"});
                    return s.on_l2_market_view(make_view(bid, ask, ts));
                };
                const auto at_anchor = with_position(45, 0.0343, 0.0345, 8'001'000);
                assert(side_qty(at_anchor, Side::Buy) == 5 * kContract);
                assert(side_qty(at_anchor, Side::Sell) > 0u);
                const auto at_036 = with_position(45, 0.0359, 0.0361, 8'002'000);
                assert(side_qty(at_036, Side::Buy) == 2 * kContract);
            }
            // (c) Cap enforcement: filling every adding-side quote each view stops at |position| == L0_ct(P) and
            // never passes it -- anchor 50 ct, 0.036-frame mid 47 ct, old75 mid 0.1919 -> 8 ct; both sides; K=8 ->
            // 100 ct and K=12 -> 150 ct at the anchor.
            {
                const auto fill_to_cap = [&](double k, double bid, double ask, Side add_side,
                                             int max_views) -> uint64_t {
                    L2MarketMakerBaseConfig c = okx_config();
                    c.policy.target_notional_usd = 4.30;
                    c.policy.usd_cap_k = k;
                    L2MarketMakerBase s(c);
                    uint64_t next_id = 1;
                    uint64_t ts = 8'100'000;
                    int64_t pos = 0;
                    int64_t max_abs = 0;
                    for (int view = 0; view < max_views; ++view)
                    {
                        ts += 1000;
                        const auto orders = s.on_l2_market_view(make_view(bid, ask, ts));
                        int64_t view_added = 0;
                        for (const auto& o : orders)
                        {
                            if (o.side != add_side) continue;
                            StrategyOrder sent = o;
                            sent.order_id = next_id++;
                            s.on_order_submitted(sent);
                            s.on_order_update(ExecutionReport{
                                .order_id = sent.order_id,
                                .side = add_side == Side::Buy ? exchange::Side::Buy : exchange::Side::Sell,
                                .exec_type = ExecType::Trade,
                                .symbol = std::string(kSym),
                                .price = sent.price,
                                .quantity = sent.quantity,
                                .owner = "MarketMaker"});
                            view_added += static_cast<int64_t>(sent.quantity);
                        }
                        pos += view_added;
                        max_abs = std::max(max_abs, pos < 0 ? -pos : pos);
                        if (view_added == 0) break;  // the adding side is silent at the cap
                    }
                    return static_cast<uint64_t>(max_abs);
                };
                assert(fill_to_cap(4.0, 0.0343, 0.0345, Side::Buy, 12) == 50 * kContract);
                assert(fill_to_cap(4.0, 0.0343, 0.0345, Side::Sell, 12) == 50 * kContract);
                assert(fill_to_cap(4.0, 0.0359, 0.0361, Side::Buy, 12) == 47 * kContract);
                assert(fill_to_cap(4.0, 0.1918, 0.1920, Side::Buy, 20) == 8 * kContract);
                assert(fill_to_cap(8.0, 0.0343, 0.0345, Side::Buy, 20) == 100 * kContract);
                assert(fill_to_cap(12.0, 0.0343, 0.0345, Side::Buy, 30) == 150 * kContract);
            }
            // (d) A-S comfort follows the effective cap by default: at 45 ct and P=0.036 the USD cap's comfort is
            // L0=47 ct (u=45/47) so the A-S-shifted add quote sits two ticks lower than the 50-ct contract base
            // (u=0.9); an explicit --skew-limit=50 ct decouples the comfort and reproduces the contract-base quote.
            {
                const auto skew_add_bid = [&](bool use_usd, bool set_skew_limit) {
                    L2MarketMakerBaseConfig c = okx_config();
                    c.policy.target_notional_usd = 4.30;
                    if (use_usd) c.policy.usd_cap_k = 4.0;
                    c.quote.base_spread = 20 * kTick;  // wide enough that the A-S shift is not clamped at the touch
                    c.risk.as_skew_bps = 1000.0;       // 100 bps at full inventory: a visible tick shift
                    c.risk.as_skew_steady = true;
                    c.risk.linear_skew_off = true;     // isolate the A-S term; the comfort denominator is the test
                    if (set_skew_limit) c.risk.skew_limit = 500'000'000;
                    L2MarketMakerBase s(c);
                    (void)s.on_l2_market_view(make_view(0.0359, 0.0361, 8'200'000));
                    s.on_order_submitted(StrategyOrder{Side::Buy, kSym, 0.036, 45 * kContract, 901});
                    s.on_order_update(ExecutionReport{
                        .order_id = 901,
                        .side = exchange::Side::Buy,
                        .exec_type = ExecType::Trade,
                        .symbol = kSym,
                        .price = 0.036,
                        .quantity = 45 * kContract,
                        .owner = "MarketMaker"});
                    return s.on_l2_market_view(make_view(0.0359, 0.0361, 8'201'000));
                };
                const auto capped = skew_add_bid(true, false);
                const auto contract = skew_add_bid(false, false);
                const auto decoupled = skew_add_bid(true, true);
                const double capped_bid = side_price(capped, Side::Buy);
                const double contract_bid = side_price(contract, Side::Buy);
                const double decoupled_bid = side_price(decoupled, Side::Buy);
                // u=45/47 vs u=45/50: shift 0.0034468 vs 0.0032400 -> floor tick 0.0305 vs 0.0307.
                assert(near(contract_bid, 0.0307, 1e-9));
                assert(near(capped_bid, 0.0305, 1e-9));
                assert(near(decoupled_bid, contract_bid, 1e-9));
            }
        }

        // 6c4. A1 v3.1 size-skew at the strategy (replay-only; SK1/SK2): hard = continuous (1-u)^2 taper on every add
        // plus adding-side silence at age>=S; soft = m=1 at age<S, m=clamp((1-u)^2, min_lot/base_clip, 1) at
        // age>=S, no silence, closing full; u = |position|/risk_limit() = normalized |q|*P*ctVal/(K*N0) under
        // --usd-cap-k=K. P=0.0344 -> K=12 L0=150 ct, K=8 L0=100 ct, 13-ct base clip.
        {
            const auto side_qty = [](const std::vector<StrategyOrder>& orders, Side side) -> uint64_t {
                for (const auto& o : orders)
                    if (o.side == side) return o.quantity;
                return 0;
            };
            // Seed a long position of `pos_units` at the first view, then quote `age_s` seconds later.
            const auto quote_at_age = [&](double k, double pos_units, double age_s, const std::string& mode,
                                          double taper_p, double stop_s, int64_t fixed_cap = 0) {
                L2MarketMakerBaseConfig c = okx_config();
                if (fixed_cap > 0)
                    c.risk.inventory_limit = fixed_cap;
                else
                    c.policy.usd_cap_k = k;
                c.policy.target_notional_usd = 4.30;
                c.risk.aging_add_stop_s = stop_s;
                c.risk.aging_add_stop_mode = mode;
                c.risk.clip_taper_p = taper_p;
                L2MarketMakerBase s(c);
                const uint64_t t0 = 8'000'000ULL;
                (void)s.on_l2_market_view(make_view(0.0343, 0.0345, t0));
                const uint64_t qty = static_cast<uint64_t>(pos_units);
                s.on_order_submitted(StrategyOrder{Side::Buy, kSym, 0.0344, qty, 950});
                s.on_order_update(ExecutionReport{.order_id = 950,
                                                  .side = exchange::Side::Buy,
                                                  .exec_type = ExecType::Trade,
                                                  .symbol = kSym,
                                                  .price = 0.0344,
                                                  .quantity = qty,
                                                  .owner = "MarketMaker"});
                const uint64_t ts = t0 + static_cast<uint64_t>(std::llround(age_s * 1.0e6));
                return s.on_l2_market_view(make_view(0.0343, 0.0345, ts));
            };
            const double ct = static_cast<double>(kContract);
            // (a) One-clip u at K=12/K=8: 12.5 ct -> u=1/12 (m=0.840278) -> 13-ct clip tapers to 10 ct; u=1/8
            // (m=0.765625) -> 9 ct; at age 599 s (<S) m=1 so the add stays 13 ct; closing side always 13 ct.
            {
                const auto k12_old = quote_at_age(12.0, 12.5 * ct, 601.0, "soft", 2.0, 600.0);
                assert(side_qty(k12_old, Side::Buy) == 10 * kContract);
                assert(side_qty(k12_old, Side::Sell) == 13 * kContract);
                const auto k8_old = quote_at_age(8.0, 12.5 * ct, 601.0, "soft", 2.0, 600.0);
                assert(side_qty(k8_old, Side::Buy) == 9 * kContract);
                assert(side_qty(k8_old, Side::Sell) == 13 * kContract);
                const auto k12_young = quote_at_age(12.0, 12.5 * ct, 599.0, "soft", 2.0, 600.0);
                assert(side_qty(k12_young, Side::Buy) == 13 * kContract);  // age<S: m=1, no taper
                assert(side_qty(k12_young, Side::Sell) == 13 * kContract);
            }
            // (b) High-u and min-lot floor (K=12, L0=150 ct): pos 75 ct -> u=0.5, m=0.25 -> 3 ct; pos 120 ct ->
            // u=0.8, m=0.04 -> 0.52 ct -> one lot (1 ct); the closing side stays 13 ct.
            {
                const auto mid_u = quote_at_age(12.0, 75 * ct, 601.0, "soft", 2.0, 600.0);
                assert(side_qty(mid_u, Side::Buy) == 3 * kContract);
                assert(side_qty(mid_u, Side::Sell) == 13 * kContract);
                const auto hi_u = quote_at_age(12.0, 120 * ct, 601.0, "soft", 2.0, 600.0);
                assert(side_qty(hi_u, Side::Buy) == 1 * kContract);
                assert(side_qty(hi_u, Side::Sell) == 13 * kContract);
            }
            // (c) SK1 hard = taper at every age + silence at age>=S: K=12 at 12.5 ct -> age 10 s adds 10 ct;
            // age 601 s adds nothing; closing 13 ct.  Default mode (no string set) == explicit hard.
            {
                const auto sk1_young = quote_at_age(12.0, 12.5 * ct, 10.0, "hard", 2.0, 600.0);
                assert(side_qty(sk1_young, Side::Buy) == 10 * kContract);
                assert(side_qty(sk1_young, Side::Sell) == 13 * kContract);
                const auto sk1_old = quote_at_age(12.0, 12.5 * ct, 601.0, "hard", 2.0, 600.0);
                assert(side_qty(sk1_old, Side::Buy) == 0u);
                assert(side_qty(sk1_old, Side::Sell) == 13 * kContract);
                L2MarketMakerBaseConfig def = okx_config();
                def.policy.usd_cap_k = 12.0;
                def.policy.target_notional_usd = 4.30;
                def.risk.aging_add_stop_s = 600.0;
                def.risk.clip_taper_p = 2.0;
                assert(def.risk.aging_add_stop_mode == "hard");
                L2MarketMakerBase sd(def);
                const uint64_t t0 = 8'000'000ULL;
                (void)sd.on_l2_market_view(make_view(0.0343, 0.0345, t0));
                const uint64_t qty = static_cast<uint64_t>(12.5 * ct);
                sd.on_order_submitted(StrategyOrder{Side::Buy, kSym, 0.0344, qty, 951});
                sd.on_order_update(ExecutionReport{.order_id = 951,
                                                   .side = exchange::Side::Buy,
                                                   .exec_type = ExecType::Trade,
                                                   .symbol = kSym,
                                                   .price = 0.0344,
                                                   .quantity = qty,
                                                   .owner = "MarketMaker"});
                const auto def_old = sd.on_l2_market_view(make_view(0.0343, 0.0345, t0 + 601'000'000ULL));
                assert(side_qty(def_old, Side::Buy) == 0u);
                assert(side_qty(def_old, Side::Sell) == 13 * kContract);
            }
            // (d) u is normalized to L0_eff: same 12.5-ct position at P=0.0344, taper p=2, soft age 601 s:
            //  - K=12 (L0=150) -> u=1/12 -> 10 ct;  - fixed 50-ct base -> u=0.25, m=0.5625 -> 13*0.5625=7.31 -> 7 ct.
            // (This is why the K=8/12 arms must be read on the normalized-u basis, not the old 50-ct denominator.)
            {
                const auto fixed = quote_at_age(0.0, 12.5 * ct, 601.0, "soft", 2.0, 600.0, 500'000'000);
                assert(side_qty(fixed, Side::Buy) == 7 * kContract);
                const auto k12 = quote_at_age(12.0, 12.5 * ct, 601.0, "soft", 2.0, 600.0);
                assert(side_qty(k12, Side::Buy) == 10 * kContract);
            }
            // (e) Short side symmetric: position -120 ct at K=12 -> adding sell tapers to 1 ct, closing buy full 13 ct.
            {
                L2MarketMakerBaseConfig c = okx_config();
                c.policy.usd_cap_k = 12.0;
                c.policy.target_notional_usd = 4.30;
                c.risk.aging_add_stop_s = 600.0;
                c.risk.aging_add_stop_mode = "soft";
                c.risk.clip_taper_p = 2.0;
                L2MarketMakerBase s(c);
                const uint64_t t0 = 8'000'000ULL;
                (void)s.on_l2_market_view(make_view(0.0343, 0.0345, t0));
                const uint64_t qty = static_cast<uint64_t>(120 * ct);
                s.on_order_submitted(StrategyOrder{Side::Sell, kSym, 0.0345, qty, 952});
                s.on_order_update(ExecutionReport{.order_id = 952,
                                                  .side = exchange::Side::Sell,
                                                  .exec_type = ExecType::Trade,
                                                  .symbol = kSym,
                                                  .price = 0.0345,
                                                  .quantity = qty,
                                                  .owner = "MarketMaker"});
                const auto o = s.on_l2_market_view(make_view(0.0343, 0.0345, t0 + 601'000'000ULL));
                assert(side_qty(o, Side::Sell) == 1 * kContract);
                assert(side_qty(o, Side::Buy) == 13 * kContract);
            }
        }

        // 6c5. Live path: --usd-cap-k=12 with a schedule-row cap of 50 ct (500000000) uses the per-view
        // L0_ct(P)=150 at 0.0344 (the row's cap is overridden), so a 60-ct position is not silenced and its add is
        // tapered (u=60/150=0.4 -> m=0.36 -> 13*0.36=4.68 -> 4 ct); a 50-ct row cap would have silenced the adding side.
        {
            const auto side_qty = [](const std::vector<StrategyOrder>& orders, Side side) -> uint64_t {
                for (const auto& o : orders)
                    if (o.side == side) return o.quantity;
                return 0;
            };
            L2MarketMakerBaseConfig c = okx_config();
            c.policy.usd_cap_k = 12.0;
            c.policy.target_notional_usd = 4.30;
            c.risk.aging_add_stop_s = 600.0;
            c.risk.aging_add_stop_mode = "soft";
            c.risk.clip_taper_p = 2.0;
            L2MarketMakerBase s(c);
            s.set_regime(RegimeMode::Active, 100'000'000, 500'000'000, 3.0, 10.0);
            const uint64_t t0 = 8'000'000ULL;
            (void)s.on_l2_market_view(make_view(0.0343, 0.0345, t0));
            const uint64_t qty = static_cast<uint64_t>(60 * kContract);
            s.on_order_submitted(StrategyOrder{Side::Buy, kSym, 0.0344, qty, 960});
            s.on_order_update(ExecutionReport{.order_id = 960,
                                              .side = exchange::Side::Buy,
                                              .exec_type = ExecType::Trade,
                                              .symbol = kSym,
                                              .price = 0.0344,
                                              .quantity = qty,
                                              .owner = "MarketMaker"});
            const auto o = s.on_l2_market_view(make_view(0.0343, 0.0345, t0 + 601'000'000ULL));
            assert(side_qty(o, Side::Buy) == 4 * kContract);
            assert(side_qty(o, Side::Sell) == 13 * kContract);
        }

        // 6d. I2 L5 guard: at 0.20 (EV -4.58) the adding side is silent; the reducing side keeps quoting; flat is
        // fully dark; at 0.04 (EV +13) both sides quote again; add-side resting quotes are cancelled.
        {
            L2MarketMakerBaseConfig c = okx_config();
            c.policy.l5_guard = true;
            L2MarketMakerBase s(c);
            const auto high = make_view(0.1999, 0.2001, 7'000'000);
            const auto low = make_view(0.0399, 0.0401, 7'001'000);

            // Flat and silent: no quotes at all (add_blocked=3, the intended auto-silent dark state).
            assert(s.on_l2_market_view(high).empty());

            // Long 10 ct: the buy (adding) side is silent, the sell (reducing) side quotes.
            s.sync_position(10 * static_cast<int64_t>(kContract));
            auto long_orders = s.on_l2_market_view(high);
            assert(long_orders.size() == 1);
            assert(long_orders[0].side == Side::Sell);

            // Short 10 ct: the sell adds and is silent; the buy reduces and quotes.
            s.sync_position(-10 * static_cast<int64_t>(kContract));
            auto short_orders = s.on_l2_market_view(high);
            assert(short_orders.size() == 1);
            assert(short_orders[0].side == Side::Buy);

            // Active price: both sides quote again once the silent state lifts (flat here, after the previous views
            // were silent on the adding side).
            s.sync_position(0);
            auto active_orders = s.on_l2_market_view(low);
            assert(active_orders.size() == 2);

            // A resting add-side quote is cancelled on the view the guard turns silent.
            uint64_t id = 100;
            for (auto& order : active_orders) order.order_id = id++;
            for (const auto& order : active_orders) s.on_order_submitted(order);
            const auto silent_view = s.on_l2_market_view(make_view(0.1999, 0.2001, 7'002'000));
            const auto cancels = s.cancel_requests();
            assert(cancels.size() == 2);
            assert(silent_view.empty());
        }
    }

    // -------------------------------------------------------------------------------------------------
    // 7. I3 at the strategy: the cap tightens (L_eff), the skew comfort tightens (C_eff = z's denominator), the clip
    //    does not move, and the low-vol side leaves the 10/50 geometry alone.
    // -------------------------------------------------------------------------------------------------
    {
        // A high-vol shadow: 1 s returns of ~23 bps -> rv15 ~ 180 bps/sqrt(min) -> s = 0.25 -> L_eff 13, C_eff 13.
        ShadowState high_vol(false, kTick, static_cast<double>(kContract));
        warm_rv15(high_vol, 0.1719, 0.1723);
        assert(high_vol.rv15_bps_min(kSym) > 150.0);

        L2MarketMakerBaseConfig base_c = okx_config();
        L2MarketMakerBaseConfig dyn_c = okx_config();
        dyn_c.policy.dyn_budget = true;
        L2MarketMakerBase base_s(base_c);
        L2MarketMakerBase dyn_s(dyn_c);
        dyn_s.set_shadow_state(&high_vol);
        const auto view = make_view(0.1719, 0.1720, 8'000'000);
        const double mid = 0.5 * (view.top.bid_price + view.top.ask_price);

        // Flat: both sides quote and the clip is still 10 ct (I3 does not scale the order size).
        const auto flat_dyn = dyn_s.on_l2_market_view(view);
        assert(flat_dyn.size() == 2);
        assert(flat_dyn[0].quantity == 10 * kContract);
        assert(flat_dyn[1].quantity == 10 * kContract);

        // 20 ct: above L_eff 13 -> the buy (adding) side stops; the reducing sell keeps its 10 ct clip.  The skew
        // comfort is C_eff = 13, so z = 20/13 -> clamped 1 and the sell sits at the touch (0.1720); the bid target
        // moves to fair - 2*base_spread.  Without the budget, 20 < 50: both sides quote and z = 20/50 = 0.4.
        dyn_s.sync_position(20 * static_cast<int64_t>(kContract));
        base_s.sync_position(20 * static_cast<int64_t>(kContract));
        const auto dyn_orders = dyn_s.on_l2_market_view(view);
        const auto base_orders = base_s.on_l2_market_view(view);
        assert(dyn_orders.size() == 1);
        assert(dyn_orders[0].side == Side::Sell);
        assert(dyn_orders[0].quantity == 10 * kContract);
        assert(near(dyn_orders[0].price, 0.1720, 1e-9));
        assert(base_orders.size() == 2);
        const double base_bid = std::floor((mid - 3 * kTick * (1.0 + 20.0 / 50.0)) / kTick + 1e-9) * kTick;
        const double base_ask = std::ceil((mid + 3 * kTick * (1.0 - 20.0 / 50.0)) / kTick - 1e-9) * kTick;
        assert(near(base_orders[0].price, base_bid, 1e-9));
        assert(near(base_orders[1].price, base_ask, 1e-9));

        // 12 ct: below L_eff 13 -> the buy is allowed again; z = 12/13 -> the bid sits closer than at z=1.
        dyn_s.sync_position(12 * static_cast<int64_t>(kContract));
        const auto allowed = dyn_s.on_l2_market_view(view);
        assert(allowed.size() == 2);
        const double bid_12 = std::floor((mid - 3 * kTick * (1.0 + 12.0 / 13.0)) / kTick + 1e-9) * kTick;
        assert(near(allowed[0].price, bid_12, 1e-9));

        // Low-vol shadow: one-tick 1 s returns at 0.38 are 2.63 bps -> rv15 = 20.4 < 25.94 -> s = 1.27 -> L_eff = C_eff
        // = 50 (min(L0) binds): the 10/50 geometry is unchanged; at 49 ct the buy still quotes (49 < 50), at 60 ct it
        // stops (60 >= 50).  The old price 0.172 cannot show this on a 1-tick grid (5.8 bps returns -> rv15 45).
        ShadowState low_vol(false, kTick, static_cast<double>(kContract));
        warm_rv15(low_vol, 0.3799, 0.3800);
        assert(low_vol.rv15_bps_min(kSym) > 18.0 && low_vol.rv15_bps_min(kSym) < 22.0);
        L2MarketMakerBase low_s(dyn_c);
        low_s.set_shadow_state(&low_vol);
        const auto low_view = make_view(0.3799, 0.3800, 8'001'000);
        low_s.sync_position(49 * static_cast<int64_t>(kContract));
        const auto low_49 = low_s.on_l2_market_view(low_view);
        assert(low_49.size() == 2);
        low_s.sync_position(60 * static_cast<int64_t>(kContract));
        const auto low_60 = low_s.on_l2_market_view(low_view);
        assert(low_60.size() == 1);
        assert(low_60[0].side == Side::Sell);
    }


    // -------------------------------------------------------------------------------------------------
    // 8. Line-C condition-change arms (owner round 10; replay-only, defaults = the always-on I3 behaviour).
    //    activate=inventory: s applies only when rv15 > sigma_ref AND |position|/L0 >= inv_frac, else s=1
    //    (L_eff=L0, C_eff=C0); keep-skew-at-L0: C_eff=C0 (z = q/50 for UP) while only L_eff scales.
    // -------------------------------------------------------------------------------------------------
    {
        // Defaults are the always-on behaviour: no activation gate, 0.5 fraction, no keep-skew.
        {
            const iteration::PolicyConfig defaults;
            assert(!defaults.dyn_budget_activate_inventory);
            assert(near(defaults.dyn_budget_activate_inv_frac, 0.5));
            assert(!defaults.dyn_budget_keep_skew_at_l0);
        }
        // The high-vol shadow: 1 s returns ~23 bps -> rv15 ~180 > 25.94, s = 0.25 -> L_eff 13, C_eff 13.
        ShadowState high_vol(false, kTick, static_cast<double>(kContract));
        warm_rv15(high_vol, 0.1719, 0.1723);
        assert(high_vol.rv15_bps_min(kSym) > 150.0);
        const auto view = make_view(0.1719, 0.1720, 9'000'000);
        const double mid = 0.5 * (view.top.bid_price + view.top.ask_price);

        // 8a. activate=inventory at the 0.5 boundary of L0 = 50 ct (25 ct).
        L2MarketMakerBaseConfig gate_c = okx_config();
        gate_c.policy.dyn_budget = true;
        gate_c.policy.dyn_budget_activate_inventory = true;  // inv_frac default 0.5
        {
            L2MarketMakerBase s(gate_c);
            s.set_shadow_state(&high_vol);
            // 24 ct (|q|/L0 = 0.48 < 0.5): inactive -> s=1 -> L_eff = C_eff = 50; buy allowed, z = 24/50 = 0.48.
            s.sync_position(24 * static_cast<int64_t>(kContract));
            const auto inactive = s.on_l2_market_view(view);
            assert(inactive.size() == 2);
            const double bid_24 = std::floor((mid - 3 * kTick * (1.0 + 24.0 / 50.0)) / kTick + 1e-9) * kTick;
            const double ask_24 = std::ceil((mid + 3 * kTick * (1.0 - 24.0 / 50.0)) / kTick - 1e-9) * kTick;
            assert(near(inactive[0].price, bid_24, 1e-9));
            assert(near(inactive[1].price, ask_24, 1e-9));
            assert(inactive[0].quantity == 10 * kContract);  // clip untouched
        }
        {
            L2MarketMakerBase s(gate_c);
            s.set_shadow_state(&high_vol);
            // 25 ct (|q|/L0 = 0.50, the boundary is >=): active -> s=0.25 -> L_eff 13 -> the buy stops; C_eff 13 ->
            // z = 25/13 -> 1, the reducing sell sits at the touch with the 10 ct clip.
            s.sync_position(25 * static_cast<int64_t>(kContract));
            const auto active = s.on_l2_market_view(view);
            assert(active.size() == 1);
            assert(active[0].side == Side::Sell);
            assert(near(active[0].price, 0.1720, 1e-9));
            assert(active[0].quantity == 10 * kContract);
            // 30 ct: still active; the buy stays blocked.
            s.sync_position(30 * static_cast<int64_t>(kContract));
            const auto active30 = s.on_l2_market_view(view);
            assert(active30.size() == 1 && active30[0].side == Side::Sell);
            // -25 ct: active on the short side; the sell (adding) stops, the buy (reducing) sits at the touch.
            s.sync_position(-25 * static_cast<int64_t>(kContract));
            const auto short_active = s.on_l2_market_view(view);
            assert(short_active.size() == 1);
            assert(short_active[0].side == Side::Buy);
            assert(near(short_active[0].price, 0.1719, 1e-9));
        }
        // 8b. inv_frac = 0.8: the boundary is 40 ct; 35 ct stays inactive (buy allowed), 40 ct activates.
        {
            L2MarketMakerBaseConfig c = gate_c;
            c.policy.dyn_budget_activate_inv_frac = 0.8;
            L2MarketMakerBase s(c);
            s.set_shadow_state(&high_vol);
            s.sync_position(35 * static_cast<int64_t>(kContract));
            const auto at_35 = s.on_l2_market_view(view);
            assert(at_35.size() == 2);
            s.sync_position(40 * static_cast<int64_t>(kContract));
            const auto at_40 = s.on_l2_market_view(view);
            assert(at_40.size() == 1 && at_40[0].side == Side::Sell);
        }
        // 8c. The rv15 side of the gate: a low-vol shadow (rv15 20.4 <= 25.94) never activates, even at 49 ct.
        {
            ShadowState low_vol(false, kTick, static_cast<double>(kContract));
            warm_rv15(low_vol, 0.3799, 0.3800);
            assert(low_vol.rv15_bps_min(kSym) > 18.0 && low_vol.rv15_bps_min(kSym) < 22.0);
            L2MarketMakerBase s(gate_c);
            s.set_shadow_state(&low_vol);
            const auto low_view = make_view(0.3799, 0.3800, 9'001'000);
            s.sync_position(49 * static_cast<int64_t>(kContract));
            const auto low_49 = s.on_l2_market_view(low_view);
            assert(low_49.size() == 2);  // inactive: L_eff 50, 49 < 50 -> the buy still quotes
        }
        // 8d. keep-skew-at-L0 (activate=always): only L_eff scales; C_eff = C0 = 50, so z = q/50 at 20 ct -> 0.4 and
        // the reducing sell sits at 0.1722 (vs 0.1720 with the scaled comfort C_eff = 13); at 12 ct the bid is 0.1715
        // (z=0.24) vs 0.1713 (z=12/13); the clip stays 10 ct and the buy is still capped at L_eff 13 (20 > 13).
        {
            L2MarketMakerBaseConfig keep_c = okx_config();
            keep_c.policy.dyn_budget = true;
            keep_c.policy.dyn_budget_keep_skew_at_l0 = true;
            L2MarketMakerBase keep_s(keep_c);
            keep_s.set_shadow_state(&high_vol);
            keep_s.sync_position(20 * static_cast<int64_t>(kContract));
            const auto keep_20 = keep_s.on_l2_market_view(view);
            assert(keep_20.size() == 1);
            assert(keep_20[0].side == Side::Sell);
            assert(near(keep_20[0].price, 0.1722, 1e-9));
            assert(keep_20[0].quantity == 10 * kContract);
            keep_s.sync_position(12 * static_cast<int64_t>(kContract));
            const auto keep_12 = keep_s.on_l2_market_view(view);
            assert(keep_12.size() == 2);
            const double keep_bid_12 = std::floor((mid - 3 * kTick * (1.0 + 12.0 / 50.0)) / kTick + 1e-9) * kTick;
            assert(near(keep_12[0].price, keep_bid_12, 1e-9));
            // The default (scaled comfort) at the same positions, for the price contrast.
            L2MarketMakerBaseConfig scale_c = okx_config();
            scale_c.policy.dyn_budget = true;
            L2MarketMakerBase scale_s(scale_c);
            scale_s.set_shadow_state(&high_vol);
            scale_s.sync_position(20 * static_cast<int64_t>(kContract));
            const auto scale_20 = scale_s.on_l2_market_view(view);
            assert(scale_20.size() == 1 && scale_20[0].side == Side::Sell);
            assert(near(scale_20[0].price, 0.1720, 1e-9));
            scale_s.sync_position(12 * static_cast<int64_t>(kContract));
            const auto scale_12 = scale_s.on_l2_market_view(view);
            assert(scale_12.size() == 2);
            const double scale_bid_12 = std::floor((mid - 3 * kTick * (1.0 + 12.0 / 13.0)) / kTick + 1e-9) * kTick;
            assert(near(scale_12[0].price, scale_bid_12, 1e-9));
            assert(keep_bid_12 != scale_bid_12);
        }
    }


    // -------------------------------------------------------------------------------------------------
    // 9. The flag parser for the Line-C arms (replay-only): canonical lowercase `--dyn-budget-keep-skew-at-l0`, the
    //    capitalised `-L0` alias, `--dyn-budget-activate=always|inventory`, the fraction range, and the refusals
    //    (need --dyn-budget; a fraction with activate=always).
    // -------------------------------------------------------------------------------------------------
    {
        std::ofstream("/tmp/tq_iter_trades.csv") << "created_time,price,size,side\n";
        std::ofstream("/tmp/tq_iter_depth.jsonl") << "{}\n";
        const std::vector<std::string> base{"toy_quant", "l2_replay", "/tmp/tq_iter_trades.csv",
                                            "/tmp/tq_iter_depth.jsonl", "UP-USDT-SWAP", "0", "active_l2", "1",
                                            "prorata"};
        auto parse = [&](std::vector<std::string> extra) {
            AppConfig cfg;
            std::string error;
            std::vector<std::string> all = base;
            all.insert(all.end(), extra.begin(), extra.end());
            std::vector<char*> argv;
            argv.reserve(all.size());
            for (auto& a : all) argv.push_back(a.data());
            const bool ok = parse_config(static_cast<int>(argv.size()), argv.data(), cfg, error);
            return std::make_pair(ok, cfg);
        };
        {
            const auto r = parse({"--dyn-budget", "--dyn-budget-keep-skew-at-l0"});
            assert(r.first && r.second.dyn_budget_keep_skew_at_l0);
        }
        {
            const auto r = parse({"--dyn-budget", "--dyn-budget-keep-skew-at-L0"});  // alias
            assert(r.first && r.second.dyn_budget_keep_skew_at_l0);
        }
        {
            const auto r = parse({"--dyn-budget", "--dyn-budget-activate=inventory",
                                  "--dyn-budget-activate-inv-frac=0.8"});
            assert(r.first && r.second.dyn_budget_activate == "inventory" &&
                   near(r.second.dyn_budget_activate_inv_frac, 0.8));
        }
        {
            const auto r = parse({"--dyn-budget", "--dyn-budget-keep-skew-at-l0",
                                  "--dyn-budget-activate=inventory"});
            assert(r.first && r.second.dyn_budget_keep_skew_at_l0 && r.second.dyn_budget_activate == "inventory");
        }
        // Defaults: always-on, 0.5, keep-skew off, and no condition flag needs naming --dyn-budget when absent.
        {
            const auto r = parse({"--dyn-budget"});
            assert(r.first && r.second.dyn_budget_activate == "always" &&
                   near(r.second.dyn_budget_activate_inv_frac, 0.5) && !r.second.dyn_budget_keep_skew_at_l0);
        }
        assert(!parse({"--dyn-budget-activate=inventory"}).first);                     // needs --dyn-budget
        assert(!parse({"--dyn-budget", "--dyn-budget-activate=maybe"}).first);         // always|inventory
        assert(!parse({"--dyn-budget", "--dyn-budget-activate=inventory",
                       "--dyn-budget-activate-inv-frac=1.5"}).first);                  // 0..1
        assert(!parse({"--dyn-budget", "--dyn-budget-activate-inv-frac=0.8"}).first);  // needs activate=inventory
    }

    // -------------------------------------------------------------------------------------------------
    // M4 layer split (offline protocol §6) + M2a/M3/M4 flag parsing and refusals.
    // -------------------------------------------------------------------------------------------------
    {
        using iteration::layer_split_contracts;
        // T in {1,2,3,18,19,34} x F in {0.30,0.50,0.70}: L1 + L2 == T, L2 >= 0, and 1 <= L1 <= T-1 for T >= 2.
        for (int64_t T : {1, 2, 3, 18, 19, 34})
        {
            for (double F : {0.30, 0.50, 0.70})
            {
                const auto [l1, l2] = layer_split_contracts(T, F);
                assert(l1 + l2 == T);
                if (T == 1) { assert(l1 == 1 && l2 == 0); }
                else { assert(l1 >= 1 && l1 <= T - 1 && l2 >= 0); }
            }
        }
        // F = 0.50 with even T is Base's equal split; T = 0 sends nothing.
        for (int64_t T : {2, 18, 34})
        {
            const auto [l1, l2] = layer_split_contracts(T, 0.50);
            assert(l1 == T / 2 && l2 == T / 2);
        }
        assert((layer_split_contracts(0, 0.50) == std::make_pair<int64_t, int64_t>(0, 0)));
        // Half away from zero: T=3, F=0.30 -> round(0.9)=1 / L2=2; F=0.70 -> round(2.1)=2 / L2=1; T=19, F=0.50 -> 10/9.
        assert((layer_split_contracts(3, 0.30) == std::make_pair<int64_t, int64_t>(1, 2)));
        assert((layer_split_contracts(3, 0.70) == std::make_pair<int64_t, int64_t>(2, 1)));
        assert((layer_split_contracts(19, 0.50) == std::make_pair<int64_t, int64_t>(10, 9)));
        // T=18: F=0.30 -> round(5.4)=5 / 13; F=0.70 -> round(12.6)=13 / 5.
        assert((layer_split_contracts(18, 0.30) == std::make_pair<int64_t, int64_t>(5, 13)));
        assert((layer_split_contracts(18, 0.70) == std::make_pair<int64_t, int64_t>(13, 5)));

        std::ofstream("/tmp/tq_iter_trades.csv") << "created_time,price,size,side\n";
        std::ofstream("/tmp/tq_iter_depth.jsonl") << "{}\n";
        const std::vector<std::string> base{"toy_quant", "l2_replay", "/tmp/tq_iter_trades.csv",
                                            "/tmp/tq_iter_depth.jsonl", "UP-USDT-SWAP", "0", "active_l2", "1",
                                            "prorata"};
        auto parse = [&](std::vector<std::string> extra) {
            AppConfig cfg;
            std::string error;
            std::vector<std::string> all = base;
            all.insert(all.end(), extra.begin(), extra.end());
            std::vector<char*> argv;
            argv.reserve(all.size());
            for (auto& a : all) argv.push_back(a.data());
            const bool ok = parse_config(static_cast<int>(argv.size()), argv.data(), cfg, error);
            return std::make_pair(ok, cfg);
        };
        // M2a: accepted value and the refusals (0 / negative / above the exponent ceiling).
        {
            const auto r = parse({"--clip-taper-p=1"});
            assert(r.first && r.second.clip_taper_p == 1.0);
            assert(parse({"--clip-taper-p=2"}).first);
            const auto off = parse({"--clip-taper-p=0"});
            assert(off.first && off.second.clip_taper_p == 0.0);  // 0 = off (live key, 0-default emission safe)
            assert(!parse({"--clip-taper-p=-1"}).first);
            assert(!parse({"--clip-taper-p=9"}).first);
        }
        // M3: defaults, the arm values, and the refusals (u_safe range, positive t, extras need u_safe).
        {
            const auto r = parse({"--state-taker-u-safe=0.50", "--state-taker-t=600"});
            assert(r.first && r.second.state_taker_u_safe == 0.50 && r.second.state_taker_t == 600.0);
            assert(r.second.state_taker_slice_frac == 0.25 && r.second.state_taker_walk_ticks == 5.0);
            assert(r.second.state_taker_passive_ticks == 1.0 && r.second.state_taker_rv_mult == 1.5);
            assert(r.second.state_taker_move_ticks == 2.0 && r.second.state_taker_move_window_s == 5.0);
            assert(parse({"--state-taker-u-safe=0.65"}).first);
            assert(!parse({"--state-taker-u-safe=1.5"}).first);
            assert(!parse({"--state-taker-u-safe=0"}).first);
            assert(!parse({"--state-taker-u-safe=0.50", "--state-taker-t=0"}).first);
            assert(!parse({"--state-taker-t=300"}).first);          // needs u_safe
            assert(!parse({"--state-taker-slice-frac=0.3"}).first); // needs u_safe
        }
        // M4: layer-frac value, needs --extra-layers>=1, refused with the depth ladder / layer-step; range (0,1).
        {
            const auto r = parse({"--extra-layers=1", "--layer-frac=0.30"});
            assert(r.first && r.second.layer_frac == 0.30);
            assert(parse({"--extra-layers=1", "--layer-frac=0.50"}).first);
            assert(!parse({"--layer-frac=0.30"}).first);  // no extra layer to split
            assert(!parse({"--extra-layers=1", "--layer-frac=0.0"}).first);
            assert(!parse({"--extra-layers=1", "--layer-frac=1.0"}).first);
            assert(!parse({"--extra-layers=1", "--layer-frac=0.3", "--max-depth-ratio=0.5"}).first);
            assert(!parse({"--extra-layers=1", "--layer-frac=0.3", "--layer-step-bps=2.0"}).first);
        }
        // Refused outside the l2 family (the active_l2 replay base is the l2 family; a csv run is not).
        {
            AppConfig cfg;
            std::string error;
            std::vector<std::string> argv_s{"toy_quant", "csv", "/tmp/tq_iter_trades.csv", "0", "optimized", "--clip-taper-p=1"};
            std::vector<char*> argv;
            for (auto& a : argv_s) argv.push_back(a.data());
            assert(!parse_config(static_cast<int>(argv.size()), argv.data(), cfg, error));
        }
    }

    // -------------------------------------------------------------------------------------------------
    // 10. Chain 1 parser (live key, default off): --usd-cap-k=K with N0=--target-notional-usd, the linked
    //     stop/exposure derivation and its per-profile s/e (live keys since research/up-live-keys), and the refusals
    //     (K<=0, missing N0, ambiguous pairings, s/e without K).
    // -------------------------------------------------------------------------------------------------
    {
        const std::vector<std::string> base{"toy_quant", "l2_replay", "/tmp/tq_iter_trades.csv",
                                            "/tmp/tq_iter_depth.jsonl", "UP-USDT-SWAP", "0", "active_l2", "1",
                                            "prorata"};
        auto parse = [&](std::vector<std::string> extra, AppConfig& cfg, std::string& error) {
            std::vector<std::string> all = base;
            all.insert(all.end(), extra.begin(), extra.end());
            std::vector<char*> argv;
            argv.reserve(all.size());
            for (auto& a : all) argv.push_back(a.data());
            return parse_config(static_cast<int>(argv.size()), argv.data(), cfg, error);
        };
        // Off by default: no usd-cap state and the two risk limits stay at their configured (0) values.
        {
            AppConfig cfg;
            std::string error;
            assert(parse({}, cfg, error));
            assert(cfg.usd_cap_k == 0.0);
            assert(near(cfg.usd_cap_stop_mult, 32.0 / 17.20, 1e-15));
            assert(near(cfg.usd_cap_exposure_mult, 132.8 / 17.20, 1e-15));
            assert(cfg.kill_switch_loss_usd == 0.0 && cfg.max_exposure_usd == 0.0);
        }
        // Anchor K=4/N0=4.30: L_max,USD=17.20 -> linked stop $32.00 and exposure $132.80 exactly.
        {
            AppConfig cfg;
            std::string error;
            assert(parse({"--usd-cap-k=4", "--target-notional-usd=4.30"}, cfg, error));
            assert(near(cfg.usd_cap_k, 4.0, 1e-12));
            assert(near(cfg.kill_switch_loss_usd, 32.0, 1e-9));
            assert(near(cfg.max_exposure_usd, 132.80, 1e-9));
        }
        // 2x / 3x: K=8 -> 64 / 265.6; K=12 -> 96 / 398.4.
        {
            AppConfig k8;
            std::string e8;
            assert(parse({"--usd-cap-k=8", "--target-notional-usd=4.30"}, k8, e8));
            assert(near(k8.kill_switch_loss_usd, 64.0, 1e-9));
            assert(near(k8.max_exposure_usd, 265.60, 1e-9));
            AppConfig k12;
            std::string e12;
            assert(parse({"--usd-cap-k=12", "--target-notional-usd=4.30"}, k12, e12));
            assert(near(k12.kill_switch_loss_usd, 96.0, 1e-9));
            assert(near(k12.max_exposure_usd, 398.40, 1e-9));
        }
        // Multiplier overrides replace s/e only.
        {
            AppConfig cfg;
            std::string error;
            assert(parse({"--usd-cap-k=4", "--target-notional-usd=4.30", "--usd-cap-stop-mult=2",
                          "--usd-cap-exposure-mult=5"}, cfg, error));
            assert(near(cfg.usd_cap_stop_mult, 2.0, 1e-12));
            assert(near(cfg.usd_cap_exposure_mult, 5.0, 1e-12));
            assert(near(cfg.kill_switch_loss_usd, 34.40, 1e-9));
            assert(near(cfg.max_exposure_usd, 86.00, 1e-9));
        }
        // Native per-profile s/e (live keys since research/up-live-keys): s=0.5, e=1.5 at K=12, N0=4.30 ->
        // stop 25.80 / exposure 77.40; the defaults 1.860465/7.720930 stay the 1x K=4 anchor.
        {
            AppConfig native;
            std::string error;
            assert(parse({"--usd-cap-k=12", "--target-notional-usd=4.30", "--usd-cap-stop-mult=0.5",
                          "--usd-cap-exposure-mult=1.5", "--kill-switch-loss-usd=25.8",
                          "--max-exposure-usd=77.4"}, native, error));
            assert(near(native.usd_cap_stop_mult, 0.5, 1e-12) && near(native.usd_cap_exposure_mult, 1.5, 1e-12));
            assert(near(native.kill_switch_loss_usd, 25.8, 1e-9) && near(native.max_exposure_usd, 77.4, 1e-9));
            AppConfig derived;
            std::string de;
            assert(parse({"--usd-cap-k=12", "--target-notional-usd=4.30", "--usd-cap-stop-mult=0.5",
                          "--usd-cap-exposure-mult=1.5"}, derived, de));
            assert(near(derived.kill_switch_loss_usd, 25.8, 1e-9) && near(derived.max_exposure_usd, 77.4, 1e-9));
            AppConfig bad_stop;
            std::string bse;
            assert(!parse({"--usd-cap-k=12", "--target-notional-usd=4.30", "--usd-cap-stop-mult=0.5",
                           "--usd-cap-exposure-mult=1.5", "--kill-switch-loss-usd=96"}, bad_stop, bse));
            assert(bse.find("25.8") != std::string::npos && bse.find("96") != std::string::npos &&
                   bse.find("s=0.500000") != std::string::npos);
            AppConfig bad_cap;
            std::string bce;
            assert(!parse({"--usd-cap-k=12", "--target-notional-usd=4.30", "--usd-cap-stop-mult=0.5",
                           "--usd-cap-exposure-mult=1.5", "--max-exposure-usd=398.4"}, bad_cap, bce));
            assert(bce.find("77.4") != std::string::npos && bce.find("398.4") != std::string::npos &&
                   bce.find("e=1.500000") != std::string::npos);
            AppConfig bad_zero;
            std::string bze;
            assert(!parse({"--usd-cap-k=12", "--target-notional-usd=4.30", "--usd-cap-stop-mult=0",
                           "--usd-cap-exposure-mult=1.5"}, bad_zero, bze));
            assert(bze.find("usd_cap_stop_mult") != std::string::npos || bze.find("usd-cap-stop-mult") != std::string::npos);
        }
        // Explicit linked limits are accepted iff equal to s*K*N0 / e*K*N0 within 0.01 (a live profile carries both);
        // absent -> derived.  --usd-cap-k=0 is the off sentinel (0 default; accepted on the live path too).
        {
            AppConfig equal;
            std::string ee;
            assert(parse({"--usd-cap-k=12", "--target-notional-usd=4.30", "--kill-switch-loss-usd=96",
                          "--max-exposure-usd=398.4"}, equal, ee));
            assert(near(equal.kill_switch_loss_usd, 96.0, 1e-9) && near(equal.max_exposure_usd, 398.40, 1e-9));
            AppConfig off;
            std::string oe;
            assert(parse({"--usd-cap-k=0"}, off, oe));
            assert(off.usd_cap_k == 0.0 && off.kill_switch_loss_usd == 0.0 && off.max_exposure_usd == 0.0);
        }
        // Refusals by name.
        const auto refused = [&](std::vector<std::string> extra, const char* needle) {
            AppConfig cfg;
            std::string error;
            const bool ok = parse(std::move(extra), cfg, error);
            assert(!ok);
            assert(error.find(needle) != std::string::npos);
        };
        refused({"--usd-cap-k=-1", "--target-notional-usd=4.30"}, "--usd-cap-k");
        refused({"--usd-cap-k=abc", "--target-notional-usd=4.30"}, "--usd-cap-k");
        refused({"--usd-cap-k=4abc", "--target-notional-usd=4.30"}, "--usd-cap-k");
        refused({"--usd-cap-k=", "--target-notional-usd=4.30"}, "--usd-cap-k");
        refused({"--usd-cap-k=4"}, "--target-notional-usd");  // N0 missing
        refused({"--usd-cap-k=4", "--target-notional-usd=4.30", "--inventory-limit=500000000"}, "--inventory-limit");
        refused({"--usd-cap-k=12", "--target-notional-usd=4.30", "--kill-switch-loss-usd=32"},
                "--kill-switch-loss-usd");
        refused({"--usd-cap-k=12", "--target-notional-usd=4.30", "--max-exposure-usd=132.8"},
                "--max-exposure-usd");
        refused({"--target-notional-usd=4.30", "--usd-cap-stop-mult=2"}, "--usd-cap-k");
        refused({"--target-notional-usd=4.30", "--usd-cap-exposure-mult=5"}, "--usd-cap-k");
        refused({"--usd-cap-k=4", "--target-notional-usd=4.30", "--usd-cap-stop-mult=0"}, "--usd-cap-stop-mult");
        refused({"--usd-cap-k=4", "--target-notional-usd=4.30", "--usd-cap-exposure-mult=-1"},
                "--usd-cap-exposure-mult");
        refused({"--usd-cap-k=4", "--target-notional-usd=4.30", "--usd-cap-stop-mult=abc"}, "--usd-cap-stop-mult");
        // A mismatch names both values (declared and derived).
        {
            AppConfig cfg;
            std::string error;
            assert(!parse({"--usd-cap-k=12", "--target-notional-usd=4.30", "--kill-switch-loss-usd=32"}, cfg, error));
            assert(error.find("96") != std::string::npos && error.find("32") != std::string::npos);
            AppConfig cfg2;
            std::string e2;
            assert(!parse({"--usd-cap-k=12", "--target-notional-usd=4.30", "--max-exposure-usd=132.8"}, cfg2, e2));
            assert(e2.find("398.4") != std::string::npos && e2.find("132.8") != std::string::npos);
        }
        // Live/ws: --usd-cap-k and its s/e are live keys; explicit equal limits are accepted, a mismatch is refused
        // naming both values, and the ws surface takes the keys too.
        {
            AppConfig live;
            std::string error;
            assert(parse({"--usd-cap-k=12", "--target-notional-usd=4.30", "--kill-switch-loss-usd=96",
                          "--max-exposure-usd=398.4", "--live-orders", "--venue-endpoint=127.0.0.1:8768",
                          "--venue-max-orders=100"}, live, error));
            assert(live.usd_cap_k == 12.0 && live.live_orders);
            assert(near(live.kill_switch_loss_usd, 96.0, 1e-9) && near(live.max_exposure_usd, 398.40, 1e-9));
            AppConfig mismatch;
            std::string me;
            assert(!parse({"--usd-cap-k=12", "--target-notional-usd=4.30", "--max-exposure-usd=132.8",
                           "--live-orders", "--venue-endpoint=127.0.0.1:8768", "--venue-max-orders=100"},
                          mismatch, me));
            assert(me.find("398.4") != std::string::npos && me.find("132.8") != std::string::npos);
            AppConfig mult;
            std::string multe;
            assert(parse({"--usd-cap-k=12", "--target-notional-usd=4.30", "--usd-cap-stop-mult=0.5",
                          "--usd-cap-exposure-mult=1.5", "--kill-switch-loss-usd=25.8",
                          "--max-exposure-usd=77.4", "--live-orders", "--venue-endpoint=127.0.0.1:8768",
                          "--venue-max-orders=100"}, mult, multe));
            assert(near(mult.kill_switch_loss_usd, 25.8, 1e-9) && near(mult.max_exposure_usd, 77.4, 1e-9) &&
                   mult.live_orders);
            AppConfig live_native_bad;
            std::string lnbe;
            assert(!parse({"--usd-cap-k=12", "--target-notional-usd=4.30", "--usd-cap-stop-mult=0.5",
                           "--usd-cap-exposure-mult=1.5", "--kill-switch-loss-usd=96", "--max-exposure-usd=77.4",
                           "--live-orders", "--venue-endpoint=127.0.0.1:8768", "--venue-max-orders=100"},
                          live_native_bad, lnbe));
            assert(lnbe.find("25.8") != std::string::npos && lnbe.find("96") != std::string::npos);
        }
        {
            std::vector<std::string> ws{"toy_quant", "ws", "127.0.0.1:1", "UP-USDT-SWAP", "active_l2", "1",
                                        "prorata", "--usd-cap-k=12", "--target-notional-usd=4.30",
                                        "--kill-switch-loss-usd=96", "--max-exposure-usd=398.4"};
            std::vector<char*> argv;
            for (auto& a : ws) argv.push_back(a.data());
            AppConfig cfg;
            std::string error;
            assert(parse_config(static_cast<int>(argv.size()), argv.data(), cfg, error));
            assert(cfg.usd_cap_k == 12.0 && cfg.mode == AppMode::WebSocket);
            assert(near(cfg.kill_switch_loss_usd, 96.0, 1e-9) && near(cfg.max_exposure_usd, 398.40, 1e-9));
            std::vector<std::string> ws_native{"toy_quant", "ws", "127.0.0.1:1", "UP-USDT-SWAP", "active_l2", "1",
                                               "prorata", "--usd-cap-k=12", "--target-notional-usd=4.30",
                                               "--usd-cap-stop-mult=0.5", "--usd-cap-exposure-mult=1.5",
                                               "--kill-switch-loss-usd=25.8", "--max-exposure-usd=77.4"};
            std::vector<char*> argv2;
            for (auto& a : ws_native) argv2.push_back(a.data());
            AppConfig cfg2;
            std::string e2;
            assert(parse_config(static_cast<int>(argv2.size()), argv2.data(), cfg2, e2));
            assert(near(cfg2.kill_switch_loss_usd, 25.8, 1e-9) && near(cfg2.max_exposure_usd, 77.4, 1e-9) &&
                   cfg2.mode == AppMode::WebSocket);
        }
    }

    // -------------------------------------------------------------------------------------------------
    // 11. A1 v3.1 soft-age parser (live key since ops/up-live-usd-cap; default hard; 0 = off for the numerics):
    //     --aging-add-stop-mode=hard|soft; soft needs --aging-add-stop-s>0 and --clip-taper-p>0; hard needs nothing;
    //     all four keys are accepted on ws/live (not replay-only).
    // -------------------------------------------------------------------------------------------------
    {
        const std::vector<std::string> base{"toy_quant", "l2_replay", "/tmp/tq_iter_trades.csv",
                                            "/tmp/tq_iter_depth.jsonl", "UP-USDT-SWAP", "0", "active_l2", "1",
                                            "prorata"};
        auto parse = [&](std::vector<std::string> extra, AppConfig& cfg, std::string& error) {
            std::vector<std::string> all = base;
            all.insert(all.end(), extra.begin(), extra.end());
            std::vector<char*> argv;
            argv.reserve(all.size());
            for (auto& a : all) argv.push_back(a.data());
            return parse_config(static_cast<int>(argv.size()), argv.data(), cfg, error);
        };
        // Default: hard, aging off, taper off, usd cap off; 0 on the numeric keys is their off sentinel.
        {
            AppConfig cfg;
            std::string error;
            assert(parse({}, cfg, error));
            assert(cfg.aging_add_stop_mode == "hard" && cfg.aging_add_stop_s == 0.0 &&
                   cfg.clip_taper_p == 0.0 && cfg.usd_cap_k == 0.0);
            AppConfig zeros;
            std::string ze;
            assert(parse({"--aging-add-stop-s=0", "--clip-taper-p=0", "--usd-cap-k=0"}, zeros, ze));
            assert(zeros.aging_add_stop_s == 0.0 && zeros.clip_taper_p == 0.0 && zeros.usd_cap_k == 0.0);
        }
        // Soft accepts with S>0 and P>0; hard accepts with S>0 or alone; SK1's existing-flag stack parses.
        {
            AppConfig soft;
            std::string e1;
            assert(parse({"--usd-cap-k=12", "--target-notional-usd=4.30", "--aging-add-stop-s=600",
                          "--clip-taper-p=2", "--aging-add-stop-mode=soft"}, soft, e1));
            assert(soft.aging_add_stop_mode == "soft" && soft.aging_add_stop_s == 600.0 &&
                   soft.clip_taper_p == 2.0 && soft.usd_cap_k == 12.0);
            AppConfig hard;
            std::string e2;
            assert(parse({"--aging-add-stop-s=600", "--aging-add-stop-mode=hard"}, hard, e2));
            assert(hard.aging_add_stop_mode == "hard" && hard.aging_add_stop_s == 600.0);
            AppConfig hard_off;
            std::string e0;
            assert(parse({"--aging-add-stop-mode=hard"}, hard_off, e0));  // hard is the default; no S needed
            assert(hard_off.aging_add_stop_mode == "hard" && hard_off.aging_add_stop_s == 0.0);
            AppConfig sk1;
            std::string e3;
            assert(parse({"--usd-cap-k=8", "--target-notional-usd=4.30", "--clip-taper-p=2",
                          "--aging-add-stop-s=600"}, sk1, e3));
            assert(sk1.aging_add_stop_mode == "hard" && sk1.clip_taper_p == 2.0 && sk1.aging_add_stop_s == 600.0);
        }
        // Refusals by name: an unknown mode, soft without S or P, and out-of-range numeric values.
        const auto refused = [&](std::vector<std::string> extra, const char* needle) {
            AppConfig cfg;
            std::string error;
            const bool ok = parse(std::move(extra), cfg, error);
            assert(!ok);
            assert(error.find(needle) != std::string::npos);
        };
        refused({"--aging-add-stop-mode=soft", "--clip-taper-p=2"}, "--aging-add-stop-s");
        refused({"--aging-add-stop-mode=soft", "--aging-add-stop-s=600"}, "--clip-taper-p");
        refused({"--aging-add-stop-mode=soft", "--aging-add-stop-s=600", "--clip-taper-p=0"}, "--clip-taper-p");
        refused({"--aging-add-stop-s=600", "--clip-taper-p=2", "--aging-add-stop-mode=maybe"},
                "--aging-add-stop-mode");
        refused({"--aging-add-stop-s=600", "--aging-add-stop-mode="}, "--aging-add-stop-mode");
        refused({"--aging-add-stop-s=-1"}, "--aging-add-stop-s");
        refused({"--clip-taper-p=-1"}, "--clip-taper-p");
        refused({"--clip-taper-p=9"}, "--clip-taper-p");
        // Live/ws: the A1 keys are live keys; soft and hard are accepted on ws and with --live-orders.
        {
            AppConfig live;
            std::string error;
            assert(parse({"--usd-cap-k=12", "--target-notional-usd=4.30", "--aging-add-stop-s=600",
                          "--clip-taper-p=2", "--aging-add-stop-mode=soft", "--kill-switch-loss-usd=96",
                          "--max-exposure-usd=398.4", "--live-orders", "--venue-endpoint=127.0.0.1:8768",
                          "--venue-max-orders=100"}, live, error));
            assert(live.aging_add_stop_mode == "soft" && live.live_orders);
            AppConfig live_bad;
            std::string be;
            // Soft still needs S and P on the live path (missing S is refused, not silently off).
            assert(!parse({"--clip-taper-p=2", "--aging-add-stop-mode=soft",
                           "--live-orders", "--venue-endpoint=127.0.0.1:8768", "--venue-max-orders=100"},
                          live_bad, be));
            assert(be.find("--aging-add-stop-s") != std::string::npos);
        }
        for (bool soft : {true, false})
        {
            std::vector<std::string> ws{"toy_quant", "ws", "127.0.0.1:1", "UP-USDT-SWAP", "active_l2", "1",
                                        "prorata", "--aging-add-stop-s=600"};
            if (soft)
            {
                ws.push_back("--clip-taper-p=2");
                ws.push_back("--aging-add-stop-mode=soft");
            }
            else
            {
                ws.push_back("--aging-add-stop-mode=hard");
            }
            std::vector<char*> argv;
            for (auto& a : ws) argv.push_back(a.data());
            AppConfig cfg;
            std::string error;
            assert(parse_config(static_cast<int>(argv.size()), argv.data(), cfg, error));
            assert(cfg.mode == AppMode::WebSocket &&
                   cfg.aging_add_stop_mode == (soft ? "soft" : "hard"));
        }
    }


    // -------------------------------------------------------------------------------------------------
    // 12. NES native Phase 0: aging clocks (tick-scale / diffusion / activity) and the ∫u dt budget.
    // -------------------------------------------------------------------------------------------------
    {
        // 12a. Pure arithmetic: distance-scaling, diffusion tau, activity rate, budget factor/quantity/tick rate.
        assert(near(iteration::aging_effective_distance_bps(15.0, 3.0), 15.0, 1e-9));   // 5 ticks
        assert(near(iteration::aging_effective_distance_bps(15.0, 10.0), 20.0, 1e-9));  // round(1.5)=2 ticks
        assert(near(iteration::aging_tick_scaled_tau_s(600, 15, 30, 1800, false), 1200.0, 1e-9));
        assert(near(iteration::aging_tick_scaled_tau_s(600, 15, 30, 1800, true), 600.0 * std::sqrt(2.0), 1e-9));
        assert(near(iteration::aging_tick_scaled_tau_s(600, 15, 10, 1800, false), 600.0, 1e-9));  // max(1, ratio)
        assert(near(iteration::aging_tick_scaled_tau_s(600, 15, 60, 900, false), 900.0, 1e-9));   // tau_max cap
        assert(near(iteration::aging_diffusion_tau_s(1.0, 15.0, 15.0, 60.0, 1800.0), 60.0, 1e-9));
        assert(near(iteration::aging_diffusion_tau_s(1.0, 30.0, 10.0, 60.0, 1800.0), 540.0, 1e-9));  // 60*9
        assert(near(iteration::aging_diffusion_tau_s(1.0, 15.0, 0.0, 60.0, 1800.0), 300.0, 1e-9));   // warmup
        assert(near(iteration::aging_diffusion_tau_s(1.0, 15.0, 1.0, 60.0, 1800.0), 1800.0, 1e-9));  // clamp high
        assert(near(iteration::activity_clock_rate(0.0, 0.0, 0.25, 4.0), 0.25, 1e-9));    // dead book -> lo
        assert(near(iteration::activity_clock_rate(100.0, 100.0, 0.25, 4.0), 1.0, 1e-9));
        assert(near(iteration::activity_clock_rate(500.0, 100.0, 0.25, 4.0), 4.0, 1e-9));  // clamp hi
        assert(near(iteration::activity_clock_rate(10.0, 100.0, 0.25, 4.0), 0.25, 1e-9));  // clamp lo
        assert(near(iteration::activity_clock_rate(50.0, 0.0, 0.25, 4.0), 4.0, 1e-9));     // burst, no median
        assert(near(iteration::aging_budget_factor(0.0, 600.0, 2.0), 1.0, 1e-12));
        assert(near(iteration::aging_budget_factor(300.0, 600.0, 2.0), 0.75, 1e-12));
        assert(near(iteration::aging_budget_factor(600.0, 600.0, 2.0), 0.0, 1e-12));
        assert(near(iteration::aging_budget_factor(700.0, 600.0, 2.0), 0.0, 1e-12));
        assert(near(iteration::aging_budget_tick_rate(15.0, 30.0, false), 0.5, 1e-9));
        assert(near(iteration::aging_budget_tick_rate(15.0, 30.0, true), 1.0 / std::sqrt(2.0), 1e-9));
        assert(near(iteration::aging_budget_tick_rate(15.0, 10.0, false), 1.0, 1e-9));
        const double upc = static_cast<double>(kContract);
        // 10 ct base clip: b=300/600 (p=2) -> m=0.75 -> 7.5 -> 8 ct (nearest contract); 2-ct floor wins at b=290/300;
        // hard seal at b>=B; a vanishing taper clamps to the venue minimum (1 ct).
        assert(iteration::aging_budget_quantity(10 * kContract, 300.0, 600.0, 2.0, 0.0, upc, 1 * kContract) ==
               8 * kContract);
        assert(iteration::aging_budget_quantity(10 * kContract, 290.0, 300.0, 2.0, 2.0, upc, 1 * kContract) ==
               2 * kContract);
        assert(iteration::aging_budget_quantity(10 * kContract, 600.0, 600.0, 2.0, 0.0, upc, 1 * kContract) == 0);
        assert(iteration::aging_budget_quantity(10 * kContract, 595.0, 600.0, 2.0, 0.0, upc, 1 * kContract) ==
               1 * kContract);
    }
    {
        const auto side_qty = [](const std::vector<StrategyOrder>& orders, Side side) -> uint64_t {
            for (const auto& o : orders)
                if (o.side == side) return o.quantity;
            return 0;
        };
        const uint64_t t0 = 1'000'000'000ULL;  // fixture clock: microseconds (clock_units_per_second -> 1e6)
        // Seed a 25-ct long at t0 (u = 25/50 = 0.5; base clip 10 ct; closing 10 ct).
        const auto open_long = [&](L2MarketMakerBase& s, uint64_t order_id) {
            (void)s.on_l2_market_view(make_view(0.0343, 0.0345, t0));
            const uint64_t qty = 25 * kContract;
            s.on_order_submitted(StrategyOrder{Side::Buy, kSym, 0.0344, qty, order_id});
            s.on_order_update(ExecutionReport{.order_id = order_id,
                                              .side = exchange::Side::Buy,
                                              .exec_type = ExecType::Trade,
                                              .symbol = kSym,
                                              .price = 0.0344,
                                              .quantity = qty,
                                              .owner = "MarketMaker"});
        };
        // 12b. Budget, wall clock, p=2: t0+600 -> b=300 -> m=0.75 -> 8 ct; t0+1200 -> b=600 -> hard seal (add 0,
        // closing full 10 ct); a 5-ct reduction at that view resets the anchor, so t0+1210 adds again (b=4).
        {
            L2MarketMakerBaseConfig c = okx_config();
            c.risk.aging_budget_u_s = 600.0;
            c.risk.aging_budget_taper_p = 2.0;
            c.risk.aging_budget_clock = "wall";
            L2MarketMakerBase s(c);
            open_long(s, 970);
            auto o = s.on_l2_market_view(make_view(0.0343, 0.0345, t0 + 600'000'000ULL));
            assert(side_qty(o, Side::Buy) == 8 * kContract);
            assert(side_qty(o, Side::Sell) == 10 * kContract);
            o = s.on_l2_market_view(make_view(0.0343, 0.0345, t0 + 1200'000'000ULL));
            assert(side_qty(o, Side::Buy) == 0);
            assert(side_qty(o, Side::Sell) == 10 * kContract);
            s.on_order_submitted(StrategyOrder{Side::Sell, kSym, 0.0344, 5 * kContract, 971});
            s.on_order_update(ExecutionReport{.order_id = 971,
                                              .side = exchange::Side::Sell,
                                              .exec_type = ExecType::Trade,
                                              .symbol = kSym,
                                              .price = 0.0344,
                                              .quantity = 5 * kContract,
                                              .owner = "MarketMaker"});
            o = s.on_l2_market_view(make_view(0.0343, 0.0345, t0 + 1210'000'000ULL));
            assert(side_qty(o, Side::Buy) == 10 * kContract);
            assert(side_qty(o, Side::Sell) == 10 * kContract);
        }
        // 12c. Budget taper-min in contracts: B_u=300, t0+580 -> b=290, m=0.0656 -> 0.66 ct -> 1 ct; a 2-ct floor
        // keeps 2 ct.
        {
            L2MarketMakerBaseConfig c = okx_config();
            c.risk.aging_budget_u_s = 300.0;
            c.risk.aging_budget_taper_p = 2.0;
            c.risk.aging_budget_taper_min = 2.0;
            L2MarketMakerBase s(c);
            open_long(s, 972);
            auto o = s.on_l2_market_view(make_view(0.0343, 0.0345, t0 + 580'000'000ULL));
            assert(side_qty(o, Side::Buy) == 2 * kContract);
            assert(side_qty(o, Side::Sell) == 10 * kContract);
        }
        // 12d. Budget, activity clock: a dead book runs at lo=0.25 (b=150 at t0+1200 -> m=0.9375 -> 9 ct, not the
        // wall seal); a burst on a quiet book (short 400 vs median bucket 100 -> r=4) gives b=0.5*120*4=240 at
        // t0+120 -> m=0.84 -> 8 ct.
        {
            const auto open_burst = [&](bool burst) {
                L2MarketMakerBaseConfig c = okx_config();
                c.risk.aging_budget_u_s = 600.0;
                c.risk.aging_budget_clock = "activity";
                c.risk.aging_activity_short_s = 60.0;
                c.risk.aging_activity_median_s = 300.0;
                c.risk.aging_activity_lo = 0.25;
                c.risk.aging_activity_hi = 4.0;
                L2MarketMakerBase s(c);
                open_long(s, 973);
                const auto trade = [&](uint64_t ts, uint64_t qty) {
                    MarketTrade tr;
                    tr.ts = ts;
                    tr.price = 1.0;
                    tr.quantity = qty;
                    tr.aggressor_side = Side::Buy;
                    s.on_market_trade(tr);
                };
                if (burst)
                {
                    // quiet 100 per bucket at t0-70/-10/+50/+110/+170 s; the short window (t0+140..t0+200 for the
                    // t0+200 view; here t0+60..t0+120 for the t0+120 view) holds 400.
                    trade(t0 - 70'000'000ULL, 100);
                    trade(t0 - 10'000'000ULL, 100);
                    trade(t0 + 50'000'000ULL, 100);
                    trade(t0 + 90'000'000ULL, 400);  // short window for the t0+120 view
                    return s.on_l2_market_view(make_view(0.0343, 0.0345, t0 + 120'000'000ULL));
                }
                return s.on_l2_market_view(make_view(0.0343, 0.0345, t0 + 1200'000'000ULL));
            };
            auto dead = open_burst(false);
            assert(side_qty(dead, Side::Buy) == 9 * kContract);
            assert(side_qty(dead, Side::Sell) == 10 * kContract);
            auto hot = open_burst(true);
            assert(side_qty(hot, Side::Buy) == 8 * kContract);
            assert(side_qty(hot, Side::Sell) == 10 * kContract);
        }
        // 12e. Activity clock scales the aging add-stop: with aging_add_stop_s=100 and pos 25 ct at t0+200 s, a dead
        // book (r=0.25 -> age 50 s) keeps the add; a quiet book (r=1.0 -> age 200 s) hard-seals it; closing full.
        {
            const auto at_200 = [&](bool quiet) {
                L2MarketMakerBaseConfig c = okx_config();
                c.risk.aging_add_stop_s = 100.0;
                c.risk.aging_add_stop_mode = "hard";
                c.risk.aging_add_stop_clock = "activity";
                c.risk.aging_activity_short_s = 60.0;
                c.risk.aging_activity_median_s = 300.0;
                L2MarketMakerBase s(c);
                open_long(s, 974);
                if (quiet)
                {
                    for (uint64_t ts : {t0 - 70'000'000ULL, t0 - 10'000'000ULL, t0 + 50'000'000ULL,
                                        t0 + 110'000'000ULL, t0 + 170'000'000ULL})
                    {
                        MarketTrade tr;
                        tr.ts = ts;
                        tr.price = 1.0;
                        tr.quantity = 100;
                        tr.aggressor_side = Side::Buy;
                        s.on_market_trade(tr);
                    }
                }
                return s.on_l2_market_view(make_view(0.0343, 0.0345, t0 + 200'000'000ULL));
            };
            auto dead = at_200(false);
            assert(side_qty(dead, Side::Buy) == 10 * kContract);
            assert(side_qty(dead, Side::Sell) == 10 * kContract);
            auto quiet = at_200(true);
            assert(side_qty(quiet, Side::Buy) == 0);
            assert(side_qty(quiet, Side::Sell) == 10 * kContract);
        }
    }
        // 12e2. --as-skew-ticks=N: equals --as-skew-bps=N*tick_bps at the same price (same outward rounding), and is
        // the tick-anchored ruler for other tick regimes.
        {
            const uint64_t t0 = 1'000'000'000ULL;
            const auto quote_skew = [&](double bps, double ticks, double bid, double ask) {
                L2MarketMakerBaseConfig c = okx_config();
                c.risk.as_skew_bps = bps;
                c.risk.as_skew_ticks = ticks;
                c.risk.as_skew_steady = true;
                L2MarketMakerBase s(c);
                s.sync_position(25 * kContract);
                return s.on_l2_market_view(make_view(bid, ask, t0));
            };
            const double tb = iteration::tick_bps_at(kTick, 0.172);
            const auto fixed = quote_skew(2.0, 0.0, 0.1719, 0.1721);
            const auto scaled = quote_skew(0.0, 2.0 / tb, 0.1719, 0.1721);
            assert(!fixed.empty() && fixed.size() == scaled.size());
            for (std::size_t i = 0; i < fixed.size(); ++i)
            {
                assert(fixed[i].side == scaled[i].side && fixed[i].price == scaled[i].price &&
                       fixed[i].quantity == scaled[i].quantity);
            }
        }
    // 12f. Parser: the new flags, their companions, and the replay-only boundary (live keys do not carry them).
    {
        const std::vector<std::string> base{"toy_quant", "l2_replay", "/tmp/tq_iter_trades.csv",
                                            "/tmp/tq_iter_depth.jsonl", "UP-USDT-SWAP", "0", "active_l2", "1",
                                            "prorata"};
        auto parse = [&](std::vector<std::string> extra, AppConfig& cfg, std::string& error) {
            std::vector<std::string> all = base;
            all.insert(all.end(), extra.begin(), extra.end());
            std::vector<char*> argv;
            argv.reserve(all.size());
            for (auto& a : all) argv.push_back(a.data());
            return parse_config(static_cast<int>(argv.size()), argv.data(), cfg, error);
        };
        const auto accepted = [&](std::vector<std::string> extra, const std::function<void(const AppConfig&)>& check) {
            AppConfig cfg;
            std::string error;
            const bool ok = parse(std::move(extra), cfg, error);
            assert(ok);
            if (ok) check(cfg);
            (void)error;
        };
        const auto refused = [&](std::vector<std::string> extra, const char* needle) {
            AppConfig cfg;
            std::string error;
            const bool ok = parse(std::move(extra), cfg, error);
            assert(!ok);
            if (!ok) assert(error.find(needle) != std::string::npos);
        };
        accepted({"--inventory-limit=500000000", "--aging-budget-u-s=600", "--aging-budget-taper-p=2",
                  "--aging-budget-taper-min=1", "--aging-budget-clock=wall"},
                 [](const AppConfig& c) {
                     assert(c.aging_budget_u_s == 600.0 && c.aging_budget_taper_p == 2.0 &&
                            c.aging_budget_taper_min == 1.0 && c.aging_budget_clock == "wall");
                 });
        accepted({"--inventory-limit=500000000", "--aging-budget-u-s=600", "--aging-budget-clock=activity"},
                 [](const AppConfig& c) { assert(c.aging_budget_clock == "activity"); });
        accepted({"--inventory-limit=500000000", "--quote-distance-bps=15", "--aging-budget-u-s=600",
                  "--aging-budget-clock=tick", "--aging-budget-tick-scale=sqrt"},
                 [](const AppConfig& c) {
                     assert(c.aging_budget_clock == "tick" && c.aging_budget_tick_scale == "sqrt" &&
                            c.base_spread_bps == 15.0);
                 });
        accepted({"--aging-add-stop-s=600", "--aging-add-stop-tick-scale=linear", "--quote-distance-bps=15"},
                 [](const AppConfig& c) {
                     assert(c.aging_add_stop_tick_scale == "linear" && c.aging_add_stop_s == 600.0);
                 });
        accepted({"--aging-add-stop-s=600", "--aging-add-stop-diffusion-k=1", "--quote-distance-bps=15"},
                 [](const AppConfig& c) { assert(c.aging_add_stop_diffusion_k == 1.0); });
        accepted({"--aging-add-stop-s=600", "--aging-add-stop-min-adverse-bps=5"},
                 [](const AppConfig& c) { assert(c.aging_add_stop_min_adverse_bps == 5.0); });
        accepted({"--aging-add-stop-s=600", "--aging-add-stop-clock=activity"},
                 [](const AppConfig& c) { assert(c.aging_add_stop_clock == "activity"); });
        refused({"--aging-budget-clock=activity"}, "--aging-budget-u-s");
        refused({"--aging-budget-taper-p=3"}, "--aging-budget-u-s");
        refused({"--aging-budget-u-s=-1"}, "--aging-budget-u-s");
        refused({"--inventory-limit=500000000", "--aging-budget-u-s=600", "--aging-budget-clock=wat"},
                "--aging-budget-clock");
        refused({"--inventory-limit=500000000", "--aging-budget-u-s=600", "--aging-budget-clock=tick"},
                "--quote-distance-bps");
        refused({"--inventory-limit=500000000", "--aging-budget-u-s=600", "--aging-budget-tick-scale=sqrt"},
                "--aging-budget-clock=tick");
        refused({"--inventory-limit=500000000", "--aging-budget-u-s=600", "--aging-budget-clock=activity",
                 "--aging-activity-lo=2", "--aging-activity-hi=1"},
                "--aging-activity-lo");
        refused({"--aging-activity-short-s=30"}, "--aging-activity-*");
        refused({"--aging-add-stop-tick-scale=linear", "--aging-add-stop-s=600"}, "--quote-distance-bps");
        refused({"--aging-add-stop-s=600", "--aging-add-stop-diffusion-k=1", "--aging-add-stop-tick-scale=linear",
                 "--quote-distance-bps=15"},
                "--aging-add-stop-tick-scale and --aging-add-stop-diffusion-k");
        refused({"--aging-add-stop-min-adverse-bps=5"}, "--aging-add-stop-min-adverse-bps");
        refused({"--aging-add-stop-s=600", "--aging-add-stop-clock=activity", "--aging-add-stop-tick-scale=linear",
                 "--quote-distance-bps=15"},
                "--aging-add-stop-clock=activity");
        refused({"--aging-add-stop-clock=activity"}, "aging phase");
        refused({"--aging-add-stop-s=600", "--aging-add-stop-diffusion-k=1"}, "--quote-distance-bps");
        refused({"--aging-budget-u-s=600"}, "--aging-budget-u-s needs a position cap");
        accepted({"--as-skew-ticks=10", "--as-skew-steady"},
                 [](const AppConfig& c) { assert(c.as_skew_ticks == 10.0 && c.as_skew_steady); });
        refused({"--as-skew-bps=10", "--as-skew-ticks=10", "--as-skew-steady"}, "--as-skew-bps and --as-skew-ticks");
        refused({"--as-skew-ticks=10"}, "--as-skew-ticks activates");
        refused({"--as-skew-ticks=-1", "--as-skew-steady"}, "--as-skew-ticks");
        // 2026-12-26 tick-regime hardening (research/up-c2-bps): the refresh threshold and the A-S volatility
        // reference each have a tick-count and a physical bps ruler (one threshold, two units: refused together);
        // depth_shift_bps is promoted from a replay-only flag to a profile-carried live key.
        accepted({"--refresh-price-bps=25"},
                 [](const AppConfig& c) { assert(c.refresh_price_bps == 25.0 && c.refresh_price_ticks_override == 0); });
        accepted({"--as-skew-vol-scale-ref-bps=125", "--as-skew-steady"},
                 [](const AppConfig& c) {
                     assert(c.as_skew_vol_scale_ref_bps == 125.0 && c.as_skew_vol_scale_ref == 0.0 &&
                            c.as_skew_steady);
                 });
        accepted({"--depth-shift-bps=50", "--signal-mode=depth_noguard"},
                 [](const AppConfig& c) { assert(c.depth_shift_bps == 50.0); });
        refused({"--refresh-price-ticks=1", "--refresh-price-bps=25"}, "one refresh threshold");
        refused({"--as-skew-vol-scale-ref=5", "--as-skew-vol-scale-ref-bps=125"}, "one volatility reference");
        refused({"--refresh-price-bps=-1"}, "refresh-price-bps must not be negative");
        refused({"--as-skew-vol-scale-ref-bps=-1"}, "as-skew-vol-scale-ref-bps must not be negative");
        refused({"--depth-shift-bps=1001"}, "depth-shift-bps");
        {
            AppConfig live;
            std::string error;
            assert(parse({"--refresh-price-bps=25", "--as-skew-vol-scale-ref-bps=125", "--as-skew-steady",
                          "--depth-shift-bps=50", "--live-orders", "--venue-endpoint=127.0.0.1:8768",
                          "--venue-max-orders=100"}, live, error));
            assert(live.live_orders && live.refresh_price_bps == 25.0 && live.as_skew_vol_scale_ref_bps == 125.0 &&
                   live.depth_shift_bps == 50.0);
        }
        {
            AppConfig live;
            std::string error;
            assert(parse({"--as-skew-ticks=10", "--as-skew-steady", "--live-orders", "--venue-endpoint=127.0.0.1:8768",
                          "--venue-max-orders=100"}, live, error));
            assert(live.as_skew_ticks == 10.0 && live.as_skew_steady && live.live_orders);
        }
        // Live keys since research/up-live-keys: the clocks, activity parameters, budget and tick-scaled skew are
        // accepted with --live-orders and on ws; the diffusion threshold, min-adverse conjunction and min-s floor stay
        // replay-only and are refused on the live surface.
        {
            AppConfig live;
            std::string error;
            assert(parse({"--inventory-limit=500000000", "--aging-budget-u-s=600", "--aging-budget-clock=activity",
                          "--aging-add-stop-s=600", "--aging-add-stop-clock=activity", "--as-skew-ticks=10",
                          "--as-skew-steady", "--live-orders", "--venue-endpoint=127.0.0.1:8768",
                          "--venue-max-orders=100"}, live, error));
            assert(live.live_orders && live.aging_budget_u_s == 600.0 &&
                   live.aging_budget_clock == "activity" && live.aging_add_stop_clock == "activity" &&
                   live.as_skew_ticks == 10.0);
            AppConfig live_tick;
            std::string lte;
            assert(parse({"--aging-add-stop-s=600", "--aging-add-stop-tick-scale=linear", "--quote-distance-bps=15",
                          "--aging-add-stop-max-s=1200", "--live-orders", "--venue-endpoint=127.0.0.1:8768",
                          "--venue-max-orders=100"}, live_tick, lte));
            assert(live_tick.live_orders && live_tick.aging_add_stop_tick_scale == "linear" &&
                   live_tick.aging_add_stop_max_s == 1200.0);
            AppConfig live_diffusion;
            std::string de;
            assert(!parse({"--aging-add-stop-s=600", "--aging-add-stop-diffusion-k=1", "--quote-distance-bps=15",
                           "--live-orders", "--venue-endpoint=127.0.0.1:8768", "--venue-max-orders=100"},
                          live_diffusion, de));
            assert(de.find("replay-only") != std::string::npos);
            AppConfig live_adverse;
            std::string ae;
            assert(!parse({"--aging-add-stop-s=600", "--aging-add-stop-min-adverse-bps=5", "--live-orders",
                           "--venue-endpoint=127.0.0.1:8768", "--venue-max-orders=100"}, live_adverse, ae));
            assert(ae.find("replay-only") != std::string::npos);
        }
        {
            std::vector<std::string> ws{"toy_quant", "ws", "127.0.0.1:1", "UP-USDT-SWAP", "active_l2", "1", "prorata",
                                        "--inventory-limit=500000000", "--aging-budget-u-s=600",
                                        "--aging-budget-clock=activity", "--aging-add-stop-s=600",
                                        "--aging-add-stop-clock=activity", "--as-skew-ticks=10", "--as-skew-steady"};
            std::vector<char*> argv;
            for (auto& a : ws) argv.push_back(a.data());
            AppConfig cfg;
            std::string error;
            assert(parse_config(static_cast<int>(argv.size()), argv.data(), cfg, error));
            assert(cfg.mode == AppMode::WebSocket && cfg.aging_budget_u_s == 600.0 &&
                   cfg.aging_budget_clock == "activity" && cfg.as_skew_ticks == 10.0);
            std::vector<std::string> ws_diffusion = ws;
            ws_diffusion.push_back("--aging-add-stop-diffusion-k=1");
            ws_diffusion.push_back("--quote-distance-bps=15");
            std::vector<char*> argv2;
            for (auto& a : ws_diffusion) argv2.push_back(a.data());
            AppConfig cfg2;
            std::string error2;
            assert(!parse_config(static_cast<int>(argv2.size()), argv2.data(), cfg2, error2));
            assert(error2.find("replay-only") != std::string::npos);
        }
        // Effective venue tick override (replay-only, --venue-tick-size / --venue-tick-ack): a tick differing from the
        // compiled spec is refused without the acknowledgement and accepted with it; a tick matching the compiled spec
        // needs no acknowledgement; the flags are refused on ws and on a two-book replay; bad values are refused by name.
        // UP compiled tick is 0.00001 from 2026-12-25: a matching tick needs no acknowledgement, a divergent
        // tick (0.0001) is refused without it and accepted with it.
        accepted({"--venue-tick-size=0.00001"},
                 [](const AppConfig& c) {
                     assert(c.has_venue_tick_size && c.venue_tick_size == 0.00001 && !c.venue_tick_ack);
                 });
        accepted({"--venue-tick-size=0.00001", "--venue-tick-ack"},
                 [](const AppConfig& c) {
                     assert(c.has_venue_tick_size && c.venue_tick_size == 0.00001 && c.venue_tick_ack);
                 });
        accepted({"--venue-tick-size=0.0001", "--venue-tick-ack"},
                 [](const AppConfig& c) {
                     assert(c.has_venue_tick_size && c.venue_tick_size == 0.0001 && c.venue_tick_ack);
                 });
        refused({"--venue-tick-size=0.0001"}, "--venue-tick-ack");
        refused({"--venue-tick-ack"}, "--venue-tick-size");
        refused({"--venue-tick-size=0"}, "--venue-tick-size");
        refused({"--venue-tick-size=-0.0001"}, "--venue-tick-size");
        refused({"--venue-tick-size=abc"}, "--venue-tick-size");
        refused({"--venue-tick-size=0.00001", "--venue-tick-ack", "--symbol-b=NES-USDT-SWAP",
                 "--trades-b=/tmp/tq_iter_trades.csv", "--depth-b=/tmp/tq_iter_depth.jsonl"},
                "two-book");
        {
            std::vector<std::string> ws{"toy_quant", "ws", "127.0.0.1:1", "UP-USDT-SWAP", "active_l2", "1", "prorata",
                                        "--venue-tick-size=0.00001", "--venue-tick-ack"};
            std::vector<char*> argv;
            for (auto& a : ws) argv.push_back(a.data());
            AppConfig cfg;
            std::string error;
            assert(!parse_config(static_cast<int>(argv.size()), argv.data(), cfg, error));
            assert(error.find("replay-only") != std::string::npos);
        }
    }

    // -------------------------------------------------------------------------------------------------
    // 12. The logged quote reference (--log-fair-ref, log-only, default off): `fair_ref`, `fair_shift_ticks` and
    //     `fair_imb` are the reference the quote target arithmetic read and the depth term's own input. `price`
    //     stays the mid, so the fields add observability without redefining a recorded one; the flag changes no
    //     quote, and the field names are grepped from a real run by `verify_l2.sh code`.
    // -------------------------------------------------------------------------------------------------
    {
        const auto side_price = [](const std::vector<StrategyOrder>& orders, Side side) -> double {
            for (const auto& o : orders)
                if (o.side == side) return o.price;
            return 0.0;
        };
        L2MarketMakerBaseConfig c = okx_config();
        c.signal.signal_mode = L2SignalMode::Depth;
        c.signal.imbalance_shift = 2.0 * kTick;  // the depth head's fixed 2-tick shift
        c.quote.base_spread_bps = 15.0;          // c2/U0 geometry: max(2, round(15 / tick_bps)) = 2 ticks at 0.04
        c.policy.target_notional_usd = 4.30;     // an I1 policy flag, so update_iteration runs and the fields hold
        c.signal.log_fair_ref = true;
        L2MarketMakerBase maker(c);
        L2MarketView view = make_view(0.0400, 0.0402, 8'000'000);  // mid 0.0401, one tick wide
        view.depth_imbalance = 0.25;                                // shift = 0.25 * 2 ticks = +0.5 tick
        const auto orders = maker.on_l2_market_view(view);
        assert(orders.size() == 2u);
        // mid 0.0401 + 0.25 * 2 ticks = 0.04015; half width 2 ticks -> bid floor(0.03995) = 0.0399, ask ceil(0.04035)
        // = 0.0404: the reference, and the quotes built from it, are the shifted ones.
        assert(near(maker.iteration_fair_ref(), 0.04015, 1e-12));
        assert(near(maker.iteration_fair_shift_ticks(), 0.5, 1e-9));
        assert(near(maker.iteration_fair_imbalance(), 0.25, 1e-12));
        assert(near(side_price(orders, Side::Buy), 0.0399, 1e-12));
        assert(near(side_price(orders, Side::Sell), 0.0404, 1e-12));
        // Default off in the config; and the flag is log-only -- the same view and config with it off quotes the same.
        assert(!L2MarketMakerBaseConfig{}.signal.log_fair_ref);
        L2MarketMakerBaseConfig off = c;
        off.signal.log_fair_ref = false;
        L2MarketMakerBase off_maker(off);
        const auto off_orders = off_maker.on_l2_market_view(view);
        assert(off_orders.size() == orders.size());
        for (std::size_t i = 0; i < orders.size(); ++i)
        {
            assert(off_orders[i].side == orders[i].side);
            assert(near(off_orders[i].price, orders[i].price, 1e-12));
            assert(off_orders[i].quantity == orders[i].quantity);
        }
        // The wall-persistence gate swaps the depth term's source: both the shift and fair_imb read the credible
        // imbalance, so the one helper cannot disagree with itself.
        L2MarketMakerBaseConfig gated_config = c;
        gated_config.signal.wall_gate_ms = 500;
        L2MarketMakerBase gated(gated_config);
        L2MarketView gated_view = view;
        gated_view.depth_imbalance_credible = 0.50;  // 1.0 tick of shift
        (void)gated.on_l2_market_view(gated_view);
        assert(near(gated.iteration_fair_ref(), 0.0402, 1e-12));
        assert(near(gated.iteration_fair_shift_ticks(), 1.0, 1e-9));
        assert(near(gated.iteration_fair_imbalance(), 0.50, 1e-12));
        // The baseline reference is the mid itself: shift 0; fair_imb still reports the view's depth imbalance,
        // which the mode does not read, so a parity reader can see the depth term was absent rather than small.
        L2MarketMakerBaseConfig baseline = c;
        baseline.signal.signal_mode = L2SignalMode::Baseline;
        baseline.signal.imbalance_shift = 0.0;
        L2MarketMakerBase base_maker(baseline);
        (void)base_maker.on_l2_market_view(view);
        assert(near(base_maker.iteration_fair_ref(), 0.0401, 1e-12));
        assert(near(base_maker.iteration_fair_shift_ticks(), 0.0, 1e-12));
        assert(near(base_maker.iteration_fair_imbalance(), 0.25, 1e-12));
    }

    // V2 carry H1: continuous holding-age decay arithmetic (pure helpers; strategy gating is smoke-tested by replay).
    {
        using namespace iteration;
        assert(near(age_decay_weight(0.0, 600.0), 0.0, 1e-15));
        assert(near(age_decay_weight(600.0, 600.0), 0.5, 1e-15));
        assert(near(age_decay_weight(1800.0, 600.0), 0.75, 1e-15));
        assert(near(age_decay_weight(-1.0, 600.0), 0.0, 1e-15));
        assert(near(age_decay_weight(600.0, 0.0), 0.0, 1e-15));
        // size: 1 at w=0, 0.625 at w=0.5 with m_min 0.25, floor 0.25, clamps m_min to [0,1]
        assert(near(age_decay_add_mult(0.0, 0.25), 1.0, 1e-15));
        assert(near(age_decay_add_mult(0.5, 0.25), 0.625, 1e-15));
        assert(near(age_decay_add_mult(1.0, 0.25), 0.25, 1e-15));
        assert(near(age_decay_add_mult(0.5, -1.0), 0.5, 1e-15));
        assert(near(age_decay_add_mult(0.5, 2.0), 1.0, 1e-15));
        // skew: long positive total_shift (targets lower), short negative (targets higher), flat zero;
        // 20 bps at w=0.5 on 0.04 = 0.00004 USD
        assert(near(age_decay_skew_usd(0.5, 20.0, 0.04, 10), 0.00004, 1e-9));
        assert(near(age_decay_skew_usd(0.5, 20.0, 0.04, -10), -0.00004, 1e-9));
        assert(near(age_decay_skew_usd(0.5, 20.0, 0.04, 0), 0.0, 1e-9));
        assert(near(age_decay_skew_usd(0.5, 0.0, 0.04, 10), 0.0, 1e-9));
        // offset: 2 ticks at w=0.5 on a 0.00001 grid = 0.00001 USD
        assert(near(age_decay_offset_usd(0.5, 2.0, 0.00001), 0.00001, 1e-9));
        assert(near(age_decay_offset_usd(0.0, 2.0, 0.00001), 0.0, 1e-9));
        assert(near(age_decay_offset_usd(0.5, 0.0, 0.00001), 0.0, 1e-9));
    }

    // V2 carry H2: the causal BTC-impulse window state (pure state machine; the ask action is smoke-tested by replay).
    {
        using namespace btc_impulse;
        bool ok = false;
        std::string err;
        Config off; off.action = "off";
        State s_off; s_off.configure(off, ok, err);
        assert(ok && err.empty());
        assert(!s_off.advance(1000000));
        Config always; always.action = "lift"; always.always = true;
        State s_always; s_always.configure(always, ok, err);
        assert(ok && err.empty());
        assert(s_always.advance(0));
        assert(s_always.advance(1000000));
        // 1 s series: 100.0 until 49 s, 101.0 from 50 s to 100 s -> +100 bps 1 s and 5 s at t=50 s.
        {
            std::ofstream f("/tmp/tq_btc_impulse_test.csv");
            f << "ts_ms,price\n";
            for (int i = 0; i <= 100; ++i)
                f << (1000000LL + i * 1000LL) << "," << (i >= 50 ? 101.0 : 100.0) << "\n";
        }
        Config u;
        u.file = "/tmp/tq_btc_impulse_test.csv";
        u.action = "lift"; u.trigger = "up"; u.move_bps = 10.0; u.confirm_bps = 3.0;
        u.window_ms = 5000; u.confirm_ms = 1000; u.ttl_ms = 30000; u.cooldown_ms = 60000; u.latency_ms = 250;
        State s_up; s_up.configure(u, ok, err);
        assert(ok && err.empty());
        assert(!s_up.advance(1000000 + 50000 - 1 + 200));  // the 50 s bar is not yet eligible (needs +250 ms)
        assert(s_up.advance(1000000 + 50000 + 250));       // event at 50 s, window [50.25 s, 80.25 s)
        assert(s_up.events() == 1);
        assert(s_up.advance(1000000 + 50000 + 250 + 29999));  // still inside the 30 s ttl
        assert(!s_up.advance(1000000 + 50000 + 250 + 30000)); // closed at exactly start + ttl
        assert(s_up.advance(1000000 + 65000));             // 65 s: still inside the 30 s ttl window
        assert(s_up.events() == 1);
        assert(!s_up.advance(1000000 + 90000));            // after the window, inside the 60 s cooldown: no new event
        assert(s_up.events() == 1);
        // a down-trigger run sees no down-impulse on this up-only path
        Config d = u; d.trigger = "down";
        State s_dn; s_dn.configure(d, ok, err);
        assert(ok);
        assert(!s_dn.advance(1000000 + 50000 + 250));
        assert(!s_dn.advance(1000000 + 65000));
        assert(s_dn.events() == 0);
        std::remove("/tmp/tq_btc_impulse_test.csv");
    }

    return 0;
}
