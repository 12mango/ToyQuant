#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

/*
-------------------------------------------
 Engine-decouple layer 4: SeatEnvelope
-------------------------------------------

The seat's declared envelope as pure arithmetic: L_max,USD = K*N0, the per-view contract cap
L0_ct(P) = max(1, floor(K*N0/(P*ct_val))), and the linked session stop/exposure s*L_max / e*L_max.

One-way dependency: nothing here includes a strategy, an order book, the clock or the config; the layers above
(MarketStateClocks -> QuotingCore -> RiskGuardrails) and the strategies call it.  The arithmetic, types and expression
order are the ones the engine used before the split (moved verbatim from iteration_policy.h, 2026-12-23, branch
`refactor/engine-decouple`) so a replay stays bit-exact.

max_exposure_usd is the declared exposure CEILING (a survival bound and the session limit), NOT a position cap: the
position cap is L0_ct(P) from usd_cap_k (NES R6, 2026-12-23).  `usd_cap_linked_loss_usd`/`usd_cap_linked_exposure_usd`
derive the ceiling and the session stop from the same s/e the live reader emits.
*/
namespace decouple::seat
{
// The linked session risk envelope (Chain 1): the 1x live anchor is K=4, N0=4.30 -> L_max,USD=17.20, stop $32 and
// exposure $132.80 (the 1x declared tree values), so s = 32/17.20 and e = 132.8/17.20. At K=4 those reproduce the
// 1x values exactly; the profile keys `engine.usd_cap_stop_mult`/`engine.usd_cap_exposure_mult` replace s/e.
inline constexpr double kAnchorLMaxUsd = 17.20;
inline constexpr double kStopMult = 32.0 / kAnchorLMaxUsd;
inline constexpr double kExposureMult = 132.8 / kAnchorLMaxUsd;

// L_max,USD = K * N0; a non-positive K or N0 is "no USD cap" (0), the off sentinel.
inline double l_max_usd(double k, double n0)
{
    if (!(k > 0.0) || !(n0 > 0.0)) return 0.0;
    return k * n0;
}

// L0_ct(P) = max(1, floor(K*N0/(P*ct_val))) at the view's reference mid; the 1e-9 epsilon only absorbs a binary
// division landing a hair under an integer at the exact boundary (K=4, N0=4.30, P=0.0344 -> 50).  Flooring keeps the
// contract cap at or below L_max,USD; non-positive inputs are "no cap" (0).
inline int64_t contracts(double k, double n0, double price, double ct_val)
{
    if (!(k > 0.0) || !(n0 > 0.0) || !(price > 0.0) || !(ct_val > 0.0)) return 0;
    const double raw = (k * n0) / (price * ct_val);
    return std::max<int64_t>(1, static_cast<int64_t>(std::floor(raw + 1e-9)));
}

inline double linked_loss_usd(double l_max_usd, double stop_mult)
{
    if (!(l_max_usd > 0.0) || !(stop_mult > 0.0)) return 0.0;
    return l_max_usd * stop_mult;
}

inline double linked_exposure_usd(double l_max_usd, double exposure_mult)
{
    if (!(l_max_usd > 0.0) || !(exposure_mult > 0.0)) return 0.0;
    return l_max_usd * exposure_mult;
}
}  // namespace decouple::seat
