#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <type_traits>

#include "exchange/iteration_policy.h"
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
}  // namespace

int main()
{
    test_seat_envelope();
    test_market_state();
    std::printf("decouple_layers_test OK (SeatEnvelope: anchor L_max/L0_ct, native s/e ruler, epsilon boundary, off "
                "sentinels, iteration re-exports; MarketState & Clocks: tick bps, aging distance, diffusion/tick "
                "thresholds, activity rate, budget tick rate, re-exports)\n");
    return 0;
}
