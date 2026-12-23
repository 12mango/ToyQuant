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
}  // namespace

int main()
{
    test_seat_envelope();
    std::printf("decouple_layers_test OK (SeatEnvelope: anchor L_max/L0_ct, native s/e ruler, epsilon boundary, off "
                "sentinels, iteration re-exports)\n");
    return 0;
}
