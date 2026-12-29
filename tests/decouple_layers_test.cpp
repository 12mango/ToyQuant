#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <type_traits>

#include "exchange/iteration_policy.h"
#include "strategy/decouple/plugins.h"
#include "strategy/decouple/seat_envelope.h"

// Engine-decouple layer tests.  Phase B step 1 moved the USD envelope arithmetic (SeatEnvelope) out of
// iteration_policy.h verbatim; this test pins the moved formulas, the `iteration` re-exports the strategy and the
// config still call, and the native per-profile s/e ruler the UP finalist uses.  Later steps extend the file as
// MarketState & Clocks, QuotingCore, RiskGuardrails and the cold-mechanism plugins move; a pure move must not change
// a single expression or type, so these numbers stay the engine's recorded ones.
namespace
{
void near(double got, double want, double tol, const char* what)
{
    if (!(std::abs(got - want) <= tol))
    {
        std::fprintf(stderr, "decouple_layers_test: %s: got %.17g want %.17g\n", what, got, want);
        std::abort();
    }
}

void test_seat_envelope()
{
    // Chain 1 anchor: K=4, N0=4.30 -> L_max,USD=17.20, stop $32, exposure $132.80, L0_ct=50 at P=0.0344.
    near(decouple::seat::l_max_usd(4.0, 4.30), 17.20, 1e-12, "anchor L_max");
    near(decouple::seat::kAnchorLMaxUsd, 17.20, 0.0, "anchor constant");
    near(decouple::seat::kStopMult, 32.0 / 17.20, 0.0, "s constant");
    near(decouple::seat::kExposureMult, 132.8 / 17.20, 0.0, "e constant");
    near(decouple::seat::linked_loss_usd(17.20, decouple::seat::kStopMult), 32.0, 1e-12, "anchor stop");
    near(decouple::seat::linked_exposure_usd(17.20, decouple::seat::kExposureMult), 132.80, 1e-12, "anchor exposure");
    assert(decouple::seat::contracts(4.0, 4.30, 0.0344, 10.0) == 50);
    assert(decouple::seat::contracts(4.0, 4.30, 0.0360, 10.0) == 47);
    assert(decouple::seat::contracts(8.0, 4.30, 0.0360, 10.0) == 95);
    assert(decouple::seat::contracts(12.0, 4.30, 0.0360, 10.0) == 143);
    assert(decouple::seat::contracts(12.0, 4.30, 0.0344, 10.0) == 150);

    // Native per-profile ruler (UP finalist c2): K=12, N0=4.30 -> L_max,USD=51.60; s=0.5 -> stop 25.80,
    // e=1.5 -> exposure 77.40.  The defaults 1.860465/7.720930 keep 96.00/398.40 (the 1x K=4 anchor).
    near(decouple::seat::l_max_usd(12.0, 4.30), 51.60, 1e-12, "native L_max");
    near(decouple::seat::linked_loss_usd(51.60, 0.5), 25.80, 1e-12, "native stop");
    near(decouple::seat::linked_exposure_usd(51.60, 1.5), 77.40, 1e-12, "native exposure");
    near(decouple::seat::linked_loss_usd(51.60, 32.0 / 17.20), 96.0, 1e-9, "default stop");
    near(decouple::seat::linked_exposure_usd(51.60, 132.8 / 17.20), 398.4, 1e-9, "default exposure");

    // Boundary: raw lands a hair under 50 from binary division; the same 1e-9 epsilon still floors to 50.
    const double just_below = (4.0 * 4.30) / (0.03440000000000001 * 10.0);
    assert(just_below < 50.0 && just_below > 49.999999999);
    assert(decouple::seat::contracts(4.0, 4.30, 0.03440000000000001, 10.0) == 50);

    // Invalid inputs are the off sentinel, not a cap of one contract.
    assert(decouple::seat::l_max_usd(0.0, 4.30) == 0.0);
    assert(decouple::seat::l_max_usd(4.0, 0.0) == 0.0);
    assert(decouple::seat::contracts(0.0, 4.30, 0.0344, 10.0) == 0);
    assert(decouple::seat::contracts(4.0, 4.30, 0.0, 10.0) == 0);
    assert(decouple::seat::contracts(4.0, 4.30, 0.0344, 0.0) == 0);
    assert(decouple::seat::linked_loss_usd(0.0, 0.5) == 0.0);
    assert(decouple::seat::linked_loss_usd(51.60, 0.0) == 0.0);
    assert(decouple::seat::linked_exposure_usd(51.60, -1.0) == 0.0);

    // The `iteration` re-exports are the same objects: the strategy, the app config and the old tests keep one spelling.
    static_assert(std::is_same_v<decltype(decouple::seat::contracts(4.0, 4.30, 0.0344, 10.0)), int64_t>);
    assert(iteration::usd_cap_l_max_usd(12.0, 4.30) == decouple::seat::l_max_usd(12.0, 4.30));
    assert(iteration::usd_cap_contracts(12.0, 4.30, 0.0344, 10.0) ==
           decouple::seat::contracts(12.0, 4.30, 0.0344, 10.0));
    near(iteration::usd_cap_linked_loss_usd(51.60, 0.5), 25.80, 1e-12, "iteration re-export stop");
    near(iteration::usd_cap_linked_exposure_usd(51.60, 1.5), 77.40, 1e-12, "iteration re-export exposure");
    near(iteration::kUsdCapStopMult, decouple::seat::kStopMult, 0.0, "iteration re-export s");
    near(iteration::kUsdCapExposureMult, decouple::seat::kExposureMult, 0.0, "iteration re-export e");
    static_assert(std::is_same_v<decltype(iteration::kUsdCapStopMult), const double>);
}
void test_market_state()
{
    // Layer 1: tick bps, the aging distance, diffusion and tick-scaled thresholds, the activity rate and the
    // tick-scaled budget rate.  Moved verbatim from iteration_policy.h; the defaults and the fallbacks are pinned.
    near(decouple::market::tick_bps_at(0.0001, 0.0344), 0.0001 / 0.0344 * 1e4, 1e-12, "tick bps");
    assert(decouple::market::tick_bps_at(0.0001, 0.0) == 0.0);
    assert(decouple::market::tick_bps_at(0.0001, -1.0) == 0.0);
    // d_target=15 bps snaps to max(2, round(15/29.0698)) = 2 ticks = 58.1395 bps.
    near(decouple::market::aging_effective_distance_bps(15.0, 0.0001 / 0.0344 * 1e4), 2.0 * (0.0001 / 0.0344 * 1e4),
         1e-12, "aging effective distance");
    assert(decouple::market::aging_effective_distance_bps(0.0, 29.0) == 0.0);
    near(decouple::market::aging_diffusion_tau_s(1.0, 58.1395, 100.0, 60.0, 1800.0),
         60.0, 1e-12, "diffusion tau clamps up to min_s");
    near(decouple::market::aging_diffusion_tau_s(1.0, 58.1395, 50.0, 60.0, 1800.0),
         60.0 * (58.1395 / 50.0) * (58.1395 / 50.0), 1e-9, "diffusion tau quadratic");
    near(decouple::market::aging_diffusion_tau_s(1.0, 58.1395, 0.0, 60.0, 1800.0),
         decouple::market::kAgingDiffusionWarmupFallbackS, 0.0, "diffusion cold fallback");
    assert(decouple::market::aging_diffusion_tau_s(0.0, 58.1395, 50.0, 60.0, 1800.0) == 0.0);
    near(decouple::market::aging_tick_scaled_tau_s(600.0, 20.0, 40.0, 1800.0, false), 1200.0, 1e-12, "tick tau linear");
    near(decouple::market::aging_tick_scaled_tau_s(600.0, 20.0, 40.0, 1800.0, true), 600.0 * std::sqrt(2.0), 1e-12,
         "tick tau sqrt");
    near(decouple::market::aging_tick_scaled_tau_s(600.0, 20.0, 100.0, 1000.0, false), 1000.0, 1e-12, "tick tau max");
    near(decouple::market::aging_tick_scaled_tau_s(600.0, 20.0, 10.0, 1800.0, false), 600.0, 1e-12,
         "tick tau max(1, ratio)");
    assert(decouple::market::aging_tick_scaled_tau_s(0.0, 20.0, 40.0, 1800.0, false) == 0.0);
    // activity rate: r = clamp(short/median, lo, hi); dead -> lo, burst with no median -> hi, invalid -> 1.
    near(decouple::market::activity_clock_rate(0.0, 0.0, 0.25, 4.0), 0.25, 0.0, "activity dead book");
    near(decouple::market::activity_clock_rate(10.0, 0.0, 0.25, 4.0), 4.0, 0.0, "activity burst");
    near(decouple::market::activity_clock_rate(10.0, 10.0, 0.25, 4.0), 1.0, 0.0, "activity median");
    near(decouple::market::activity_clock_rate(10.0, 2.0, 0.25, 4.0), 4.0, 0.0, "activity clamp hi");
    near(decouple::market::activity_clock_rate(2.0, 10.0, 0.25, 4.0), 0.25, 0.0, "activity clamp lo");
    near(decouple::market::activity_clock_rate(-1.0, 10.0, 0.25, 4.0), 1.0, 0.0, "activity invalid");
    // tick budget rate: 1/f(max(1, d_actual/d_target)); invalid distances leave the clock at wall speed.
    near(decouple::market::aging_budget_tick_rate(20.0, 40.0, false), 0.5, 1e-15, "budget tick linear");
    near(decouple::market::aging_budget_tick_rate(20.0, 40.0, true), 1.0 / std::sqrt(2.0), 1e-15, "budget tick sqrt");
    near(decouple::market::aging_budget_tick_rate(20.0, 10.0, false), 1.0, 0.0, "budget tick max(1, ratio)");
    near(decouple::market::aging_budget_tick_rate(0.0, 40.0, false), 1.0, 0.0, "budget tick invalid");
    // The iteration re-exports are the same functions (qualified lookup through the using-declarations).
    near(iteration::tick_bps_at(0.0001, 0.0344), decouple::market::tick_bps_at(0.0001, 0.0344), 0.0, "re-export tick");
    near(iteration::aging_effective_distance_bps(15.0, 29.0), decouple::market::aging_effective_distance_bps(15.0, 29.0),
         0.0, "re-export distance");
    near(iteration::aging_diffusion_tau_s(1.0, 58.1395, 50.0, 60.0, 1800.0),
         decouple::market::aging_diffusion_tau_s(1.0, 58.1395, 50.0, 60.0, 1800.0), 0.0, "re-export diffusion tau");
    near(iteration::aging_tick_scaled_tau_s(600.0, 20.0, 40.0, 1800.0, true),
         decouple::market::aging_tick_scaled_tau_s(600.0, 20.0, 40.0, 1800.0, true), 0.0, "re-export tick tau");
    near(iteration::activity_clock_rate(10.0, 2.0, 0.25, 4.0),
         decouple::market::activity_clock_rate(10.0, 2.0, 0.25, 4.0), 0.0, "re-export activity");
    near(iteration::aging_budget_tick_rate(20.0, 40.0, true),
         decouple::market::aging_budget_tick_rate(20.0, 40.0, true), 0.0, "re-export budget tick");
    near(iteration::kAgingDiffusionWarmupFallbackS, decouple::market::kAgingDiffusionWarmupFallbackS, 0.0,
         "re-export diffusion fallback");
}
void test_quoting_core()
{
    // Layer 2: the A half-spread, skew curve, clip taper, P1 clip/room, target notional, layer split, budget taper,
    // and sample_median (moved to layer 1).  Arithmetic and clamps are the ones the engine ran before the split.
    const double tick_bps = 0.0001 / 0.0344 * 1e4;  // 29.0698
    near(decouple::quoting::as5_q_bps(0.0), 17.583 - 7.745, 1e-12, "AS5(0)");
    near(decouple::quoting::e_as_bps(tick_bps, 0.0), 2.4 * tick_bps, 1e-12, "E[AS] tick floor wins at 29 bps");
    near(decouple::quoting::e_as_bps(1.0, 0.0), 17.583, 1e-12, "E[AS] 5 s floor");
    near(decouple::quoting::delta0_bps(tick_bps, 25.0, 0.0), 2.0 + 2.4 * tick_bps + 25.0 * std::sqrt(0.498), 1e-12,
         "delta0 bps");
    assert(decouple::quoting::delta0_ticks(tick_bps, 25.0, 0.0) == 3);
    near(decouple::quoting::delta0_bps(tick_bps, 0.0, 0.0), 2.0 + 2.4 * tick_bps, 1e-12, "delta0 negative sigma clamp");
    // The A-S volatility scale's two references (2026-12-26 tick audit): at 0.04 (tick_bps 25) R=5 ticks/s is
    // 125 bps/s, so the references agree; at 0.00001 the same physical tape reads 10x ticks/s, so the ticks/s form
    // moves to the 2.5 clamp while the bps/s form stays at 1.0.
    {
        const double tb_coarse = 25.0;  // 0.0001 at 0.04
        const double tb_fine = 2.5;     // 0.00001 at 0.04
        near(decouple::quoting::as_skew_vol_scale(5.0, tb_coarse, 5.0, 0.0), 1.0, 0.0, "A-S scale ticks ref = R");
        near(decouple::quoting::as_skew_vol_scale(5.0, tb_coarse, 0.0, 125.0), 1.0, 0.0, "A-S scale bps ref = 5 old ticks");
        near(decouple::quoting::as_skew_vol_scale(50.0, tb_fine, 5.0, 0.0), 2.5, 0.0, "A-S ticks ref clamps at fine tick");
        near(decouple::quoting::as_skew_vol_scale(50.0, tb_fine, 0.0, 125.0), 1.0, 0.0, "A-S bps ref holds at fine tick");
        near(decouple::quoting::as_skew_vol_scale(2.5, tb_coarse, 5.0, 0.0), 0.5, 0.0, "A-S floor 0.5");
        near(decouple::quoting::as_skew_vol_scale(20.0, tb_coarse, 5.0, 0.0), 2.5, 0.0, "A-S clamp 2.5");
        near(decouple::quoting::as_skew_vol_scale(0.0, tb_coarse, 5.0, 0.0), 1.0, 0.0, "A-S cold vol = 1");
        near(decouple::quoting::as_skew_vol_scale(5.0, tb_coarse, 0.0, 0.0), 1.0, 0.0, "A-S off = 1");
        near(iteration::as_skew_vol_scale(5.0, tb_coarse, 0.0, 125.0),
             decouple::quoting::as_skew_vol_scale(5.0, tb_coarse, 0.0, 125.0), 0.0, "A-S re-export");
    }
    // Skew curve: linear f(u)=u; convex sign(u)|u|^p; stepped sign(u) max(0,|u|-k)/(1-k); u clamped to [-1,1].
    near(decouple::quoting::skew_curve_value(0.5, decouple::quoting::SkewCurve::Linear, 2.0, 0.5), 0.5, 0.0, "skew linear");
    near(decouple::quoting::skew_curve_value(0.5, decouple::quoting::SkewCurve::Convex, 2.0, 0.5), 0.25, 0.0,
         "skew convex");
    near(decouple::quoting::skew_curve_value(-0.8, decouple::quoting::SkewCurve::Stepped, 2.0, 0.5), -0.6, 1e-12,
         "skew stepped negative");
    near(decouple::quoting::skew_curve_value(1.7, decouple::quoting::SkewCurve::Linear, 2.0, 0.5), 1.0, 0.0, "skew clamp");
    near(decouple::quoting::skew_curve_value(0.4, decouple::quoting::SkewCurve::Stepped, 2.0, 0.5), 0.0, 0.0,
         "skew stepped knee");
    // M2a/A1 clip taper: (1-u)^p, floored to the lot and raised to the venue minimum, never zero unless input zero.
    near(decouple::quoting::clip_taper_factor(0.5, 2.0), 0.25, 0.0, "taper factor");
    near(decouple::quoting::clip_taper_factor(1.5, 2.0), 0.0, 0.0, "taper factor clamp");
    near(decouple::quoting::clip_taper_factor(-0.5, 2.0), 1.0, 0.0, "taper factor low clamp");
    assert(decouple::quoting::clip_taper_quantity(100, 0.5, 2.0, 10.0, 10) == 20);  // floor(100*0.25)=25 -> 20
    assert(decouple::quoting::clip_taper_quantity(100, 0.99, 2.0, 10.0, 10) == 10);  // min clamp
    assert(decouple::quoting::clip_taper_quantity(0, 0.5, 2.0, 10.0, 10) == 0);
    // ∫u dt budget taper m(b) and quantity: round in contracts, raised to the taper_min floor, hard seal at b >= B_u.
    near(decouple::quoting::aging_budget_factor(0.3, 1.0, 2.0), 1.0 - 0.3 * 0.3, 1e-12, "budget factor");
    near(decouple::quoting::aging_budget_factor(1.0, 1.0, 2.0), 0.0, 0.0, "budget hard seal");
    near(decouple::quoting::aging_budget_factor(0.0, 1.0, 2.0), 1.0, 0.0, "budget at zero");
    assert(decouple::quoting::aging_budget_quantity(100, 0.5, 1.0, 2.0, 0.0, 10.0, 10) == 80);  // 10ct*0.75=7.5 -> 8ct
    assert(decouple::quoting::aging_budget_quantity(100, 1.0, 1.0, 2.0, 0.0, 10.0, 10) == 0);    // hard seal
    assert(decouple::quoting::aging_budget_quantity(100, 0.9, 1.0, 2.0, 2.0, 10.0, 10) == 20);   // taper_min 2ct floor
    // P1 clip rule: clip = min(target, floor_lot(S_MAX*q_med), room); thin-book cap or room below min -> 0.
    {
        bool share = false, room = false, fallback = false;
        assert(decouple::quoting::p1_clip_contracts(10, 20.0, 0.5, 20, 10, 10, &share, &room, &fallback) == 10);
        assert(!share && !room && !fallback);
        assert(decouple::quoting::p1_clip_contracts(10, 8.0, 0.5, 20, 10, 10, &share, &room, &fallback) == 0);
        assert(decouple::quoting::p1_clip_contracts(20, 100.0, 0.5, 10, 10, 10, &share, &room, &fallback) == 10);
        assert(room && !share && !fallback);
        assert(decouple::quoting::p1_clip_contracts(20, 0.0, 0.5, 20, 10, 10, &share, &room, &fallback) == 20);
        assert(fallback && !share && !room);
        assert(decouple::quoting::p1_clip_contracts(0, 20.0, 0.5, 20, 10, 10) == 0);
        assert(decouple::quoting::p1_clip_contracts(20, 100.0, 0.5, 5, 10, 10, &share, &room, &fallback) == 0);
        assert(room);
    }
    // Room: per-order room = floor((limit - |position| - working) / (upc * orders_per_side)); exhausted -> 0.
    assert(decouple::quoting::adding_room_contracts(1000, 200, 100, 1.0, 2) == 350);
    assert(decouple::quoting::adding_room_contracts(1000, -200, 100, 1.0, 2) == 350);
    assert(decouple::quoting::adding_room_contracts(1000, 900, 100, 1.0, 2) == 0);
    assert(decouple::quoting::adding_room_contracts(0, 0, 0, 1.0, 2) == 0);
    // Target notional: round(target/(P*ctVal)), lot grid, [min, max]; half-away rounding (12.5 -> 13).
    assert(decouple::quoting::target_notional_contracts(4.30, 0.0344, 10.0, 1, 0, 1) == 13);
    assert(decouple::quoting::target_notional_contracts(4.30, 0.0344, 10.0, 1, 0, 10) == 10);
    assert(decouple::quoting::target_notional_contracts(4.30, 0.0344, 10.0, 15, 0, 1) == 15);
    assert(decouple::quoting::target_notional_contracts(0.0, 0.0344, 10.0, 1, 0, 1) == 0);
    // Layer split: T=0 -> (0,0); T=1 -> (1,0); T>=2 -> L1=clamp(round_half_away(F*T),1,T-1), L2=T-L1.
    assert((decouple::quoting::layer_split_contracts(0, 0.5) == std::pair<int64_t, int64_t>{0, 0}));
    assert((decouple::quoting::layer_split_contracts(1, 0.5) == std::pair<int64_t, int64_t>{1, 0}));
    assert((decouple::quoting::layer_split_contracts(10, 0.5) == std::pair<int64_t, int64_t>{5, 5}));
    assert((decouple::quoting::layer_split_contracts(5, 0.5) == std::pair<int64_t, int64_t>{3, 2}));
    // sample_median (layer 1): even count -> mean of the two middle values; empty -> 0.
    near(decouple::market::sample_median({3.0, 1.0, 2.0}), 2.0, 0.0, "median odd");
    near(decouple::market::sample_median({1.0, 2.0, 3.0, 4.0}), 2.5, 0.0, "median even");
    near(decouple::market::sample_median({}), 0.0, 0.0, "median empty");
    // The iteration re-exports are the same functions; SkewCurve is the same enum.
    static_assert(std::is_same_v<iteration::SkewCurve, decouple::quoting::SkewCurve>);
    near(iteration::delta0_bps(tick_bps, 25.0, 0.0), decouple::quoting::delta0_bps(tick_bps, 25.0, 0.0), 0.0,
         "re-export delta0");
    assert(iteration::delta0_ticks(tick_bps, 25.0, 0.0) == decouple::quoting::delta0_ticks(tick_bps, 25.0, 0.0));
    near(iteration::skew_curve_value(0.5, iteration::SkewCurve::Convex, 2.0, 0.5),
         decouple::quoting::skew_curve_value(0.5, decouple::quoting::SkewCurve::Convex, 2.0, 0.5), 0.0,
         "re-export skew");
    assert(iteration::clip_taper_quantity(100, 0.5, 2.0, 10.0, 10) ==
           decouple::quoting::clip_taper_quantity(100, 0.5, 2.0, 10.0, 10));
    assert(iteration::p1_clip_contracts(10, 20.0, 0.5, 20, 10, 10) ==
           decouple::quoting::p1_clip_contracts(10, 20.0, 0.5, 20, 10, 10));
    assert(iteration::aging_budget_quantity(100, 0.5, 1.0, 2.0, 0.0, 10.0, 10) ==
           decouple::quoting::aging_budget_quantity(100, 0.5, 1.0, 2.0, 0.0, 10.0, 10));
    near(iteration::sample_median({1.0, 2.0, 3.0, 4.0}), 2.5, 0.0, "re-export sample_median");
}
void test_risk_guardrails()
{
    // Layer 3: L5 EV/silent, I3 dyn scale/contracts, the tick-scaled jump ruler, the speed halt and the jump/pause
    // state machine (window range, cooldown, directional freezes, safe-reprice request, reset semantics).
    const double tick_bps = 0.0001 / 0.0344 * 1e4;  // 29.0698
    near(decouple::risk::l5_ev_bps(tick_bps, 3.0), 3.0 * tick_bps - 2.0 - 2.4 * tick_bps, 1e-12, "L5 EV");
    assert(decouple::risk::l5_silent(0.0, 0.0));
    assert(decouple::risk::l5_silent(-1.0, 0.0));
    assert(!decouple::risk::l5_silent(0.01, 0.0));
    assert(decouple::risk::l5_silent(0.5, 1.0));
    near(decouple::risk::dyn_scale_from_rv15(25.94, 25.94, 0.25, 2.0), 1.0, 1e-12, "dyn scale neutral");
    near(decouple::risk::dyn_scale_from_rv15(12.97, 25.94, 0.25, 2.0), 2.0, 1e-12, "dyn scale clamp hi");
    near(decouple::risk::dyn_scale_from_rv15(103.76, 25.94, 0.25, 2.0), 0.25, 1e-12, "dyn scale clamp lo");
    near(decouple::risk::dyn_scale_from_rv15(0.0, 25.94, 0.25, 2.0), 1.0, 0.0, "dyn scale cold");
    assert(decouple::risk::dyn_contracts(10, 0.5) == 5);
    assert(decouple::risk::dyn_contracts(10, 1.3) == 10);  // never above base
    assert(decouple::risk::dyn_contracts(3, 0.1) == 1);    // floor one contract
    assert(decouple::risk::dyn_contracts(0, 0.5) == 0);

    // Tick-scaled jump ruler: max(20, K * tick_bps); invalid inputs return the -1 sentinel.
    near(decouple::risk::jump_threshold_bps(1.5, 0.0001, 0.0344), 1.5 * tick_bps, 1e-12, "jump ruler above floor");
    near(decouple::risk::jump_threshold_bps(1.5, 0.0001, 0.19), 20.0, 0.0, "jump ruler floor");
    assert(decouple::risk::jump_threshold_bps(0.0, 0.0001, 0.0344) == -1.0);
    assert(decouple::risk::jump_threshold_bps(1.5, 0.0, 0.0344) == -1.0);
    assert(decouple::risk::jump_threshold_bps(1.5, 0.0001, 0.0) == -1.0);

    // Speed halt: bps ruler when named and mid/tick valid; otherwise ticks; one branch live.
    assert(!decouple::risk::halted_by_speed(100.0, 0.0, 0.0, 1.0, 0.0001, 0.0344));
    assert(decouple::risk::halted_by_speed(100.0, 0.0, 0.0, 4.0, 0.0001, 0.0344));  // 4 ticks = 116.3 bps/s >= 100
    assert(decouple::risk::halted_by_speed(0.0, 6.0, 0.0, 6.0, 0.0001, 0.0344));
    assert(!decouple::risk::halted_by_speed(0.0, 6.0, 0.0, 5.999, 0.0001, 0.0344));
    assert(decouple::risk::halted_by_speed(100.0, 9.0, 0.0, 9.0, 0.0001, 0.0));  // invalid mid falls back to the tick ruler
    // Replay-only bps floor under the tick ruler (task-40): max(ticks/s at the mid, floor) bps/s.
    // Fine tick: 0.00001 at a 0.080 mid = 1.25 bps/tick, so 6 ticks/s = 7.5 bps/s is under the 9-bps floor: with the
    // floor the threshold is 9 bps/s = 7.2 ticks/s; without it, 6 ticks/s. The floor only raises the threshold.
    assert(decouple::risk::halted_by_speed(0.0, 6.0, 0.0, 6.0, 0.00001, 0.080));     // no floor: 6 ticks -> halt
    assert(decouple::risk::halted_by_speed(0.0, 6.0, 0.0, 6.5, 0.00001, 0.080));
    assert(!decouple::risk::halted_by_speed(0.0, 6.0, 9.0, 6.5, 0.00001, 0.080));   // floor 9: 6.5 ticks = 8.125 < 9
    assert(!decouple::risk::halted_by_speed(0.0, 6.0, 9.0, 7.1, 0.00001, 0.080));   // 7.1 ticks = 8.875 < 9
    assert(decouple::risk::halted_by_speed(0.0, 6.0, 9.0, 7.2, 0.00001, 0.080));    // 7.2 ticks = 9.0 >= 9 -> halt
    // Coarse tick: 0.0001 at a 0.060 mid = 16.67 bps/tick, so the 6-tick ruler (100 bps/s) is above the floor and the
    // floor cannot lower it (0.54 ticks = 9 bps/s must NOT halt).
    assert(!decouple::risk::halted_by_speed(0.0, 6.0, 9.0, 0.54, 0.0001, 0.060));
    assert(!decouple::risk::halted_by_speed(0.0, 6.0, 9.0, 5.99, 0.0001, 0.060));
    assert(decouple::risk::halted_by_speed(0.0, 6.0, 9.0, 6.0, 0.0001, 0.060));
    // The floor is inert beside the bps ruler (1 tick/s at 29.07 bps/tick = 29 bps/s: under 100, would pass a 9 floor).
    assert(!decouple::risk::halted_by_speed(100.0, 0.0, 9.0, 1.0, 0.0001, 0.0344));

    // Jump/pause state machine (units = clock units per second; 1000 = millisecond clock).
    using Params = decouple::risk::JumpPauseParams;
    Params p{};
    p.jump_ticks = 2.0;
    p.tick_size = 0.0001;
    p.jump_window_ms = 1000;
    p.jump_cooldown_ms = 2000;
    decouple::risk::JumpPauseState st;
    bool refresh = false;
    const uint64_t t0 = 1'000'000;
    st.update(p, 0.1000, 0.1000, t0 - 100, 1000, refresh);  // baseline sample at mid 0.1000
    assert(!refresh && st.last_jump_ts == 0);
    st.update(p, 0.1000, 0.1004, t0, 1000, refresh);        // mid 0.1002: range 2 ticks >= jump_ticks 2
    assert(!refresh);
    assert(st.last_jump_ts == t0);
    assert(st.jump_cooldown_until == t0 + 2000);
    assert(st.jump_pauses == 1);
    assert(st.range_active(p));
    assert(st.range_ticks > 2.0);
    assert(st.paused(t0 + 1));
    assert(!st.paused(t0 + 2000));  // ts < until; the boundary is not paused
    // A quiet view after the window expires drops the old sample: no trigger, range 0, cooldown still holds.
    st.update(p, 0.1004, 0.1004, t0 + 1500, 1000, refresh);
    assert(st.jump_pauses == 1);
    assert(!st.range_active(p));
    assert(st.range_ticks == 0.0);
    assert(st.paused(t0 + 1500));
    // Reset clears the window/cooldowns/ranges; the drift clock and the reporting counter survive (as before).
    st.reset_view();
    assert(st.samples.empty());
    assert(st.bid_cooldown_until == 0 && st.ask_cooldown_until == 0 && st.jump_cooldown_until == 0);
    assert(st.range_ticks == 0.0 && st.range_bps == 0.0);
    assert(st.last_jump_ts == t0);
    assert(st.jump_pauses == 1);
    assert(!st.paused(t0 + 1500));

    // Directional shield + safe reprice: a downward sweep freezes only the bid, requests a refresh on the arming view,
    // and a second trigger while the side is already frozen does not request again (it extends the same clock).
    Params d{};
    d.jump_bps = 12.0;
    d.tick_size = 0.0001;
    d.jump_window_ms = 1000;
    d.jump_cooldown_ms = 5000;
    d.jump_directional = true;
    d.jump_safe_reprice = true;
    decouple::risk::JumpPauseState ds;
    ds.update(d, 0.1000, 0.1004, t0, 1000, refresh);  // range ~3.99 bps < 12
    assert(!refresh && ds.jump_pauses == 0);
    ds.update(d, 0.0990, 0.0996, t0 + 100, 1000, refresh);  // mid falls 0.1002 -> 0.0993, range ~90.6 bps
    assert(refresh && ds.jump_pauses == 1);
    assert(ds.last_jump_ts == t0 + 100);
    assert(ds.bid_cooldown_until == t0 + 100 + 5000);
    assert(ds.ask_cooldown_until == 0);
    assert(ds.side_frozen(true, true, t0 + 100));
    assert(!ds.side_frozen(true, false, t0 + 100));
    ds.update(d, 0.0980, 0.0986, t0 + 200, 1000, refresh);  // still downward, bid already frozen
    assert(!refresh && ds.jump_pauses == 2);
    assert(ds.bid_cooldown_until == t0 + 200 + 5000);
    // An upward sweep arms the ask only, and requests a refresh because the ask was not frozen.
    ds.reset_view();
    ds.update(d, 0.1000, 0.1004, t0 + 10'000, 1000, refresh);  // fresh window at mid 0.1002
    assert(!refresh);
    ds.update(d, 0.1010, 0.1016, t0 + 10'100, 1000, refresh);  // mid rises to 0.1013
    assert(refresh && ds.jump_pauses == 3);
    assert(ds.ask_cooldown_until == t0 + 10'100 + 5000);
    assert(!ds.side_frozen(true, true, t0 + 10'100));
    assert(ds.side_frozen(true, false, t0 + 10'100));
    // A zero cooldown detector records the drift clock but does not pause or count a pause.
    Params z{};
    z.jump_bps = 12.0;
    z.tick_size = 0.0001;
    z.jump_window_ms = 1000;
    z.jump_cooldown_ms = 0;
    decouple::risk::JumpPauseState zs;
    zs.update(z, 0.1000, 0.1004, t0, 1000, refresh);
    zs.update(z, 0.0990, 0.0996, t0 + 100, 1000, refresh);
    assert(zs.jump_pauses == 0 && zs.last_jump_ts == t0 + 100 && zs.jump_cooldown_until == 0);
    assert(zs.range_active(z));
    // The iteration re-exports are the same functions and constants.
    near(iteration::l5_ev_bps(tick_bps, 3.0), decouple::risk::l5_ev_bps(tick_bps, 3.0), 0.0, "re-export L5 EV");
    assert(iteration::l5_silent(0.0, 0.0) == decouple::risk::l5_silent(0.0, 0.0));
    near(iteration::dyn_scale_from_rv15(12.97, 25.94, 0.25, 2.0),
         decouple::risk::dyn_scale_from_rv15(12.97, 25.94, 0.25, 2.0), 0.0, "re-export dyn scale");
    assert(iteration::dyn_contracts(10, 0.5) == decouple::risk::dyn_contracts(10, 0.5));
    near(iteration::kDynBudgetVolRefBps, 25.94, 0.0, "re-export dyn ref");
    near(iteration::kDefaultCaptureTicks, 3.0, 0.0, "re-export capture");
}
// A minimal L2MarketView for the depth-window plugin (only the fields the window reads).
L2MarketView view_at(uint64_t ts, uint64_t bid_top5, uint64_t ask_top5)
{
    L2MarketView view;
    view.ts = ts;
    view.bid_top5_depth = bid_top5;
    view.ask_top5_depth = ask_top5;
    return view;
}

void test_plugins()
{
    // Phase C: the cold-plugin seam.  Switches default off (no work); DepthDepletionPlugin (500 ms window, per-side
    // retreats, recovery debounce, counters, reset); apply_edge_cover_gate (fee/edge/markout, far/near buckets, strict
    // `<`, skip counters); flat keys unchanged (the switches are derived from the existing keys).
    decouple::plugins::ColdPluginSwitches off;
    assert(!off.any());
    assert(!off.depth_window_needed(false));
    assert(off.depth_window_needed(true));  // the ML gate still needs the shared window
    off.depth_depletion = true;
    assert(off.any());

    decouple::plugins::DepthDepletionPlugin dd;
    // Window trim: keep the last sample at or before t-500 ms; drop only when strict >.
    dd.update_window(view_at(1000, 100, 100));
    dd.update_window(view_at(1200, 90, 100));
    assert(dd.samples.size() == 2 && dd.samples.front().first == 1000);
    dd.update_window(view_at(1700, 80, 100));
    assert(dd.samples.size() == 3 && dd.samples.front().first == 1000);  // 1700-1200 == 500 kept
    dd.update_window(view_at(1701, 80, 100));
    assert(dd.samples.size() == 3 && dd.samples.front().first == 1200);  // 1701-1200 == 501 -> popped
    decouple::plugins::DepthDepletionParams dp{50.0, 2.0, 1000};
    // Detector: 60% bid drop arms the bid for ttl=1000 ms, once; recovery needs < half the threshold; timestamp equal
    // to the until-bound re-arms; the ask is untouched by a bid collapse.
    dd.samples.clear();
    dd.samples.emplace_back(1000, std::make_pair(100, 100));
    dd.update(view_at(1500, 40, 100), dp);
    assert(dd.triggers_bid == 1 && dd.triggers_ask == 0 && !dd.bid_recovered);
    assert(dd.bid_retreat_until == 2500 && dd.ask_retreat_until == 0);
    dd.update(view_at(1600, 49, 100), dp);  // 51% drop, still latched, before the until-bound
    assert(dd.triggers_bid == 1);
    dd.update(view_at(2600, 60, 100), dp);  // 40% drop: not recovered (<25% only), below threshold
    assert(!dd.bid_recovered && dd.triggers_bid == 1);
    dd.update(view_at(2700, 90, 100), dp);  // 10% drop: recovered
    assert(dd.bid_recovered && dd.triggers_bid == 1);
    dd.update(view_at(2800, 40, 100), dp);  // 60% drop, recovered, past the bound -> second arm
    assert(dd.triggers_bid == 2 && dd.bid_retreat_until == 3800);
    dd.update(view_at(2900, 100, 40), dp);  // bid recovered; 60% ask drop arms the ask
    assert(dd.triggers_ask == 1 && dd.ask_retreat_until == 3900);
    dd.reset_view();
    assert(dd.samples.empty() && dd.bid_retreat_until == 0 && dd.ask_retreat_until == 0);
    assert(dd.bid_recovered && dd.ask_recovered);
    assert(dd.triggers_bid == 2 && dd.triggers_ask == 1);  // reporting counters survive a view reset

    // Edge gate, edge_cover only: required edge = fee + edge_cover_ticks; a distance equal to it passes (strict `<`).
    decouple::plugins::EdgeCoverGateParams ep;
    ep.tick_size = 0.0001;
    ep.edge_cover_ticks = 2.0;
    decouple::plugins::MarkoutCoverEstimate no_cover;
    {
        uint64_t buy = 100, sell = 100;
        // 3 ticks away clears a 2-tick required edge on both sides (the comparison is strict `<`; the arithmetic
        // itself is binary, so a 2-tick boundary is pinned in the engine, not here).
        auto r = decouple::plugins::apply_edge_cover_gate(ep, no_cover, 0.1000, 0.0997, 0.1003, buy, sell);
        assert(buy == 100 && sell == 100 && r.edge_gate_skips == 0 && r.markout_gate_skips == 0);
        auto r2 = decouple::plugins::apply_edge_cover_gate(ep, no_cover, 0.1000, 0.0999, 0.1009, buy, sell);
        assert(buy == 0 && sell == 100 && r2.edge_gate_skips == 1 && r2.markout_gate_skips == 0);  // 1 tick < 2, ask 9
        // Zero quantities do not count a skip; the side is still zeroed.
        buy = 0; sell = 0;
        auto r3 = decouple::plugins::apply_edge_cover_gate(ep, no_cover, 0.1000, 0.0999, 0.1001, buy, sell);
        assert(buy == 0 && sell == 0 && r3.edge_gate_skips == 0);
    }
    // Edge gate, fee in ticks (the gate runs when markout_cover is on, samples below min so only the fee applies):
    // maker_fee 0.0005 at 0.1000 / 0.0001 = 0.5 ticks; 0 ticks away is refused, 1 tick passes.
    {
        ep.edge_cover_ticks = 0.0;
        ep.maker_fee_rate = 0.0005;
        ep.markout_cover = true;
        uint64_t buy = 100, sell = 100;
        auto r = decouple::plugins::apply_edge_cover_gate(ep, no_cover, 0.1000, 0.0999, 0.1000, buy, sell);
        assert(buy == 100 && sell == 0 && r.edge_gate_skips == 1);  // bid 1 tick >= 0.5; ask 0 ticks < 0.5
        ep.maker_fee_rate = 0.0;
        ep.markout_cover = false;
    }
    // Markout cover: once samples >= min, the negative markout bucket (far >= 1 tick, near < 1 tick) is added to the
    // required edge and counted separately; below min samples it is ignored.
    {
        ep.markout_cover = true;
        ep.markout_cover_min_samples = 20;
        decouple::plugins::MarkoutCoverEstimate cover;
        cover.buy_far_ticks = -0.2;
        cover.buy_near_ticks = -3.0;
        cover.sell_far_ticks = -0.2;
        cover.sell_near_ticks = -2.0;
        cover.samples = 20;
        uint64_t buy = 100, sell = 100;
        // At the reference (0 ticks -> near bucket): required buy 3 / sell 2 -> both refused and markout-counted.
        auto r = decouple::plugins::apply_edge_cover_gate(ep, cover, 0.1000, 0.1000, 0.1000, buy, sell);
        assert(buy == 0 && sell == 0 && r.edge_gate_skips == 2 && r.markout_gate_skips == 2);
        // 2 ticks away uses the far bucket (0.2): 2 >= 0.2 -> allowed both.
        buy = 100; sell = 100;
        auto r2 = decouple::plugins::apply_edge_cover_gate(ep, cover, 0.1000, 0.0998, 0.1002, buy, sell);
        assert(buy == 100 && sell == 100 && r2.edge_gate_skips == 0 && r2.markout_gate_skips == 0);
        // Below the minimum sample count the measured adverse selection is ignored (near bucket again).
        cover.samples = 19;
        buy = 100; sell = 100;
        auto r3 = decouple::plugins::apply_edge_cover_gate(ep, cover, 0.1000, 0.1000, 0.1000, buy, sell);
        assert(buy == 100 && sell == 100 && r3.edge_gate_skips == 0 && r3.markout_gate_skips == 0);
    }
    // A profitable markout (positive ticks) never adds cover: max(0, -measured) = 0.
    {
        ep.markout_cover = true;
        decouple::plugins::MarkoutCoverEstimate cover;
        cover.buy_near_ticks = 5.0;
        cover.sell_near_ticks = 5.0;
        cover.samples = 100;
        uint64_t buy = 100, sell = 100;
        auto r = decouple::plugins::apply_edge_cover_gate(ep, cover, 0.1000, 0.1000, 0.1000, buy, sell);
        assert(buy == 100 && sell == 100 && r.edge_gate_skips == 0 && r.markout_gate_skips == 0);
    }
}
}  // namespace

int main()
{
    test_seat_envelope();
    test_market_state();
    test_quoting_core();
    test_risk_guardrails();
    test_plugins();
    std::printf("decouple_layers_test OK (SeatEnvelope: anchor L_max/L0_ct, native s/e ruler, epsilon boundary, off "
                "sentinels, iteration re-exports; MarketState & Clocks: tick bps, aging distance, diffusion/tick "
                "thresholds, activity rate, budget tick rate, sample_median, re-exports; QuotingCore: E[AS]/delta0, "
                "skew curves, clip/aging-budget tapers, P1 clip/room, target notional, layer split, re-exports; "
                "RiskGuardrails: L5 EV/silent, dyn scale/contracts, jump ruler, speed halt, jump/pause state machine, "
                "re-exports; Phase C plugins: switches, DepthDepletionPlugin, edge/markout cover gate)\n");
    return 0;
}
