#pragma once

#include <algorithm>
#include "strategy/maker/regime_mode.h"
#include "strategy/maker/v2_das.h"
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "common/clock_units.h"
#include "exchange/execution_report.h"
#include "exchange/iteration_policy.h"
#include "exchange/shadow_state.h"
#include "strategy/decouple/plugins.h"
#include "strategy/strategy.h"

// The root of the L2 family. It holds the whole quoting engine -- the fair-price signal, the quote
// lifecycle, the queue-hold refresh policy and the counters -- and the two `final` classes beside it
// each add one behaviour to it: `inventory_aware_l2_market_maker.h` scales and shifts a quote by the
// position, and `active_l2_market_maker.h` halts quoting while the mid is moving fast. Both derive
// from this class rather than wrapping it, because a wrapper has to forward every virtual by hand and
// a forgotten forward changes behaviour silently instead of failing to compile.
//
// The class and its file both carry `Base` because the family is not readable from a directory listing
// otherwise: three names ending in `_l2_market_maker.h` look like siblings, and the one every other one
// extends is not the one a reader would pick.

enum class L2SignalMode
{
    Baseline,
    Depth,
    Micro,
    Flow
};

struct L2MarketMakerBaseConfig
{

    // The risk block: the position the ladder may reach; the skew's comfort and its retreat; the wind-down and the exit. Anything here bounds or sheds what the quote block places.
    struct RiskConfig
    {
        int64_t inventory_limit{100};
        // The position the quote skew is normalized against, in engine units. Zero uses `inventory_limit`, which is what
        // every recorded run carries; naming it lets a seat hold a small risk cap and still quote against the position it
        // is comfortable holding, instead of treating two contracts as an emergency at a nineteen-contract cap. The risk
        // rules -- the hard cap, the one-sided retreat -- keep reading `inventory_limit`.
        int64_t skew_limit{0};
        // The adding side stops at this fraction of the inventory cap, so the position is worked down by the closing side
        // alone instead of being carried into the mark; `inventory_limit` is the same rule at 1.0. Zero, the default,
        // quotes both sides until the cap.
        double onesided_inventory_frac{0.0};
        // The layer-2 inventory gate (--layer-gate-pos-frac=F, replay-only): once |position|/inventory_limit >= F the
        // *adding* side's extra layers are skipped while its primary quote and the whole closing side are unchanged.
        // Zero, the default, leaves every recorded run on both layers.
        double layer_gate_pos_frac{0.0};
        // Inventory aging (replay-only, default off): age = seconds since the last reduction (or since the position
        // opened). At T1 the adding side goes silent; at T2 the closing side walks in by `hold_skew_ticks`; at T3 the
        // closing side is worked by reduce-only IOC taker slices of at most `aging_taker_slice_ct` contracts
        // (0 = the whole room) crossing the spread. All zero leaves every recorded run unchanged.
        double aging_add_stop_s{0.0};
        double aging_walk_s{0.0};
        double aging_taker_s{0.0};
        uint64_t aging_taker_slice_ct{0};
        // A1 v3.1 soft-age substitute (replay-only, default "hard"): "hard" is the existing T1 silence; "soft" replaces
        // the age>=S adding-side silence with the taper m = clamp((1-u)^P, m_floor, 1) where u = |position|/risk_limit()
        // (under --usd-cap-k the normalized u = |q|*P*ctVal/(K*N0)), P = clip_taper_p and m_floor = min_order_quantity /
        // base_clip enforced by the existing min-lot clamp; m = 1 at age < S, no silence, closing side unchanged/full.
        std::string aging_add_stop_mode{"hard"};
        // M2a clip taper (--clip-taper-p=P, replay-only): adding-side clip x (1-u)^p, u=|position|/L0; closing side 100%;
        // room/share unchanged; min lot respected. Zero = off (every recorded run).
        double clip_taper_p{0.0};
        // NES native Phase 0 (replay-only, default off): aging clocks and the ∫u dt position-time budget.
        // Diffusion/tick/min-adverse clocks replace or qualify the add-stop threshold; activity scales the aging clock;
        // the budget keys are documented in iteration_policy.h (aging_budget_factor / aging_budget_quantity).
        double aging_add_stop_min_adverse_bps{0.0};
        double aging_add_stop_diffusion_k{0.0};
        double aging_add_stop_min_s{60.0};
        double aging_add_stop_max_s{1800.0};
        std::string aging_add_stop_tick_scale;
        std::string aging_add_stop_clock{"wall"};
        double aging_budget_u_s{0.0};
        double aging_budget_taper_p{2.0};
        double aging_budget_taper_min{0.0};
        std::string aging_budget_clock{"wall"};
        std::string aging_budget_tick_scale{"linear"};
        double aging_activity_short_s{60.0};
        double aging_activity_median_s{900.0};
        double aging_activity_lo{0.25};
        double aging_activity_hi{4.0};
        // M3 state-conditional active exit (--state-taker-*, replay-only; protocol §5): enter when |position|/L0 >= u_safe
        // AND the market state is active (rv15 >= rv_mult*27.5 bps/sqrt(min), the #4 retreat active, or |mid_t-mid_{t-5s}|
        // >= move_ticks); adding side silent and closing side walks in `passive_ticks` while latched; after `state_taker_t`
        // seconds latched, reduce-only IOC slices of min(room, round(slice_frac*L0)) at touch -/+ `walk_ticks` ticks (the
        // matcher walks the displayed L2 ladder) until flat or the state clears. u_safe = 0 leaves the run unchanged.
        double state_taker_u_safe{0.0};
        double state_taker_t{600.0};
        double state_taker_slice_frac{0.25};
        double state_taker_walk_ticks{5.0};
        double state_taker_passive_ticks{1.0};
        double state_taker_rv_mult{1.5};
        double state_taker_move_ticks{2.0};
        double state_taker_move_window_s{5.0};
        // M4 layer allocation (--layer-frac=F, replay-only; protocol §6): Base's per-side total T = 2*q_base split
        // L1=round(F*T), L2=T-L1; F=0.50 reproduces Base exactly. Zero = off.
        double layer_frac{0.0};
        // P1-1a closing-side give (--close-give-ct-on/off/ticks, replay-only, default off). While |position| reaches
        // on contracts the closing side's primary quote is clamped to at most `close_give_ticks` ticks behind its own
        // touch; the hysteresis stays active until |position| falls below off (0 = same as on). 1 ct =
        // units_per_contract engine units (1e7 on the USDT swaps; 1 in the unit tests). Closing side = the side that
        // reduces |position| (long -> ask, short -> bid); the adding side and the skew arithmetic are untouched.
        uint64_t close_give_ct_on{0};
        uint64_t close_give_ct_off{0};
        double close_give_ticks{1.0};
        // P1-1b cancel in-flight adds (--cancel-adds-ct-on/off, replay-only, default off). While |position| reaches on
        // contracts (hysteresis until below off) the adding side's working orders (L1+L2 and any in-flight, all in
        // open_orders_ from submit) are cancelled and no new adding quote is placed; the closing side is never
        // cancelled by this rule. On/off have the same contract units as the 1a pair.
        uint64_t cancel_adds_ct_on{0};
        uint64_t cancel_adds_ct_off{0};
        // The high-price short-inventory cap (--high-price-short-cap=price:frac): while the reference price is strictly
        // above `high_price_short_cap_price` (a binary book in its high-probability tail, where a short position carries
        // the terminal jump), the sell side may not take the position below `-frac * inventory_limit`. Zero on either
        // field leaves every recorded run unchanged; replay-only, like the exit-side geometry.
        double high_price_short_cap_price{0.0};
        double high_price_short_cap_frac{0.0};
        // From --high-price-short-cap-dwell-ms=N: the cap turns on only after the reference price has been strictly
        // above `high_price_short_cap_price` at every observed view for at least N ms. 0 is the instantaneous rule;
        // replay-only, off by default.
        uint64_t high_price_short_cap_dwell_ms{0};
        // The size throttle, which is the *state* version of the rule above: once the carried position is marked against us
        // by more than `throttle_adverse_bps` (a negative `open_pnl_bps`), the side that would add to it quotes
        // `throttle_units` -- zero pauses that side -- while the closing side keeps its full size. It removes adverse flow
        // without moving a price, which is what the wind-down's price skew was refused for. Off at zero.
        double throttle_adverse_bps{0.0};
        uint64_t throttle_units{0};
        // Inventory discipline: above this many units the position is reduced instead of carried, by an order priced
        // at the touch on the reducing side, which the engine fills as a taker. Zero, the default, leaves it off, so
        // every run that does not ask keeps the position it used to carry into the final mark.
        int64_t flatten_band_units{0};
        // The reduce-only exit: inside the wind-down (`wind_down_end` plus `wind_down_skew_minutes`) the only order is the
        // closing side at the touch, for what is carried and never more. It replaces the passive walk with a reduce-only
        // taker, so the last minutes flatten without opening the other side and without the close's cross. Off by default:
        // every recorded wind-down row was measured on the passive walk.
        bool reduce_only_exit{false};
        // The wind-down: over the last `wind_down_skew_minutes` before `wind_down_end_minute` (minutes of the UTC day, e.g.
        // 930 for 15:30), the side that closes the position walks up to `wind_down_skew_ticks` towards the inside and the
        // adding side stops opening, so the market's own noise works the residual instead of a taker cross at the end. The
        // end has to be named because the strategy cannot see the session's end: a replay's last event is only known at the
        // end of the replay. Zero minutes, the default, leaves both sides quoting as they did.
        uint64_t wind_down_skew_minutes{0};
        double wind_down_end_minute{0.0};
        double wind_down_skew_ticks{1.0};
        // The wind-down's condition: start the skew only when the carried position is marked **against** us by at least this
        // many bps of the reference price. Zero, the default, is the unconditional skew every arm before 2026-11-26 ran -- and
        // on UP at ten contracts that arm cost +11.33 to -5.43 bps of settled median by clearing a tail the week had marked in
        // our favour. A run that names this keeps the favourable tail and works only the adverse one.
        double wind_down_adverse_bps{0.0};
        // The hold-timer: once a position has been carried past `max_hold_seconds`, the side that closes it walks in by
        // `hold_skew_ticks` towards the touch -- the same whole-tick walk the wind-down makes, but keyed to the position's
        // age rather than the clock. This is the carry-variance cut: the attribution showed the inventory carry is the
        // window's 10x term, and a stale position is the position whose carry is still open. Zero (the default) is off.
        double max_hold_seconds{0.0};
        double hold_skew_ticks{1.0};
        // Avellaneda-Stoikov's reservation price is `r = s - q*gamma*sigma^2*(T - t)`: the inventory skew is proportional to
        // the risk left, and the risk left is the time to the close. The two greeks are folded into **one measurable number** --
        // bps of price shift at full inventory and a full session remaining -- so the lever is one dimension rather than two
        // that cannot be told apart on a two-hour window, and the clock is the same UTC minute-of-day the wind-down reads.
        // Zero, the default, adds nothing and leaves every recorded row standing.
        double as_skew_bps{0.0};
        // Tick-scaled A-S ruler (--as-skew-ticks=N): skew = N * tick_bps at the reference mid; replay-only; 0 = off.
        double as_skew_ticks{0.0};
        // Minutes of the UTC day, -1 when no --session-start was named: 00:00 is a real midnight start, not the unset
        // value (treating 0 as unset silently turned the finite-session clock off for a midnight-to-midnight session).
        double session_start_minute{-1.0};
        // The inventory skew that closes rather than adds: while the position is long the ask may come in to this many
        // ticks from the reference price, and while it is short the bid may, so the side that reduces the position is the
        // one that gets filled first. The adding side keeps `base_spread`, and both stay outside the touch. Zero, the
        // default, leaves the symmetric distance alone.
        double close_side_ticks{0.0};
        // The exit-side floor: the reducing side may not be quoted closer than this many ticks to the fair while the
        // position is carried, and with a positive frac only once |position|/inventory_limit has reached it. Both zero
        // leave every recorded run's geometry unchanged.
        double close_floor_ticks{0.0};
        double close_floor_frac{0.0};
        // The deep-band exit-size instrument: the reducing side quotes `exit_size_frac` of its size while |q|/limit is
        // at or beyond `exit_state_frac` and the episode's adverse displacement is under `exit_state_ticks`. Zero off.
        double exit_size_frac{0.0};
        double exit_state_ticks{16.0};
        double exit_state_frac{0.8};
        // The deep-band entry widening: the adding side's target moves `entry_widen_ticks` further from the fair while
        // |q|/limit is at or beyond `entry_widen_frac`. Zero off.
        double entry_widen_ticks{0.0};
        double entry_widen_frac{0.8};
        // The state-routed exit (Phase 2): the drift state comes from the engine's jump gate through the hook below.
        bool state_routed_exit{false};
        bool state_routed_no_taker{false};
        // The reduce-only kill's closing side: the inward lean in ticks and the timeout after which a closing order
        // crosses the spread as a taker. Both zero leave the passive quote exactly where it was.
        double reduce_only_offset_ticks{0.0};
        double reduce_only_taker_after_s{0.0};
        // The A-S skew's clock (a 24/7 seat's steady tau) and its dimensionless volatility scaling (0 = off).
        bool as_skew_steady{false};
        double as_skew_vol_scale_ref{0.0};
        // The same volatility reference written in physical bps/s, from --as-skew-vol-scale-ref-bps: the flow speed
        // `volatility_ticks * tick_bps` over a fixed bps/s reference, so a tick change does not move the ratio (at
        // 0.00001 the same tape reads ~10x the tick speed and a fixed ticks/s reference squares that into the clip).
        // 0 leaves the ticks/s reference in charge, so every recorded run is unchanged; the parser refuses naming both.
        double as_skew_vol_scale_ref_bps{0.0};
        bool as_skew_inward_round{false};
        // Full-stack glue (live key engine.linear_skew_off): zero only the proportional inventory shift
        // (`skew_ratio * half_width`); the A-S term keeps `skew_ratio` and the comfort denominator (L0 unless
        // --skew-limit). False leaves every recorded row.
        bool linear_skew_off{false};
    };

    // The quote block: sizes, spreads, the tick, the refresh cadence, the layers and the amend policy -- how a quote is shaped once the signal says where.
    struct QuoteConfig
    {
        uint64_t order_size{1};
        // The instrument's minimum tradable quantity. A quote scaled down by the weak-flow guard is raised
        // back to this rather than sent at a size the venue will refuse; 1 leaves the old behaviour.
        uint64_t min_order_quantity{1};
        double base_spread{1.0};
        // The quote's half width as basis points of the reference price: `max(min_half_width_ticks, round(bps /
        // tick_bps))` ticks, where one tick is worth `tick_size / price` of the price. A fixed tick count is a
        // different economic distance on every instrument -- UP's tick is 5.2 bps and DNA's 7.3 -- which is the
        // whole reason the rule exists. Zero, the default, leaves `base_spread` alone and every recorded number
        // where it was.
        double base_spread_bps{0.0};
        // Whether an explicit effective venue tick is in force (replay-only --venue-tick-size). It moves two things
        // together: the bps rule floors at one tick instead of the recorded two (`max(1, round(D / tick_bps))`), and
        // the grid snaps absorb the binary quotient error that otherwise puts a price already on the grid one tick
        // out at a fine tick (`0.0399 / 0.0001 = 398.99999999999994`, whose floor is 398). False is every recorded
        // run, bit-for-bit: the two-tick floor and the historical floor/ceil arithmetic stand.
        bool explicit_venue_tick{false};
        double tick_size{0.5};
        uint64_t refresh_price_ticks{1};
        // The same refresh threshold written as basis points of the last quoted fair price, from --refresh-price-bps.
        // A venue tick change moves a tick-count threshold by the tick ratio (one old tick ~25 bps at 0.04 becomes
        // ~2.5 bps at 0.00001, so the quote is pulled on ordinary noise); the bps form states the physical distance
        // once. 0 leaves the tick-count ruler in charge, so every recorded run is unchanged; the parser refuses
        // naming both.
        double refresh_price_bps{0.0};
        // The replay-only bps floor under the tick refresh ruler (--refresh-floor-bps): with the tick ruler live the
        // threshold is max(refresh ticks * tick size, floor bps of the last fair price). 0 leaves the tick ruler alone.
        double refresh_floor_bps{0.0};
        uint64_t max_quote_age{20};
        // How many quote cycles a stale quote is held while its own queue is being consumed, and the
        // inventory ratio the maker treats as neutral when quote_at_best_when_neutral is on.
        uint64_t max_queue_hold_count{3};
        double neutral_inventory_band{0.25};
        bool quote_at_best_when_neutral{false};
        // Extra passive layers behind the primary quote, each one tick further out. The fill *count* a window carries is
        // bounded by the number of orders rather than by their size -- measured 2026-11-25, doubling the clip raised the
        // notional and left the count near twenty-one -- so a second layer at the same size is the only way to quote more
        // often at the same price. Zero, the default, leaves one layer a side.
        uint64_t extra_layers{0};
        // The distance between extra layers, in basis points of the reference price, when a fixed tick would collapse them:
        // at a 0.76 bps tick "one more tick" puts the second layer on almost the same price as the first. Rounded outward to
        // the tick grid and floored at one tick, so a layer is never closer than the run asked for. Zero, the default,
        // leaves one tick a layer and every recorded number where it was.
        double layer_step_bps{0.0};
        // Move a primary quote in place instead of pulling it and placing again, when the venue can amend. Off by default;
        // the pipeline sends the cancel an engine without an amend would have taken, so a run that does not ask is unchanged.
        bool amend_instead_of_cancel{false};
        // The deadband an amend must clear, in ticks. The measured symmetric version amended on a single tick and put 239 to
        // 296 quotes at the back of a level that had just been swept, against 21 to 53 for the cancel path; two ticks is the
        // smallest move that is a decision rather than the book breathing.
        double amend_deadband_ticks{2.0};
        // The state switch: instead of amending every refresh, amend only while the book is toxic -- the mid ranging over a
        // short window, or the flow one-sided -- and keep the cancel path while it is calm. The two arms were measured
        // separately (26 fills / +9.83 closed with the cancel path, 19 / +14.87 with the two-tick retreat), and what this
        // switch buys is the fills of the first during calm intervals plus the capture of the second during sweeps. Off by
        // default, so every recorded number stands.
        bool amend_on_toxicity{false};
        // How one-sided the recent flow has to be for that state. The imbalance is `2 * buy / (buy + sell) - 1` over the
        // trade window, so 0.9 is a book whose last thirty-two prints were 95 per cent one side.
        double toxicity_imbalance{0.9};
        double edge_cover_ticks{0.0};
        // A condition rather than a quote parameter: quote only when the top of book is at least this many ticks
        // wide. The bucketed markout is why. When the spread is one tick, the best a quote can be is the touch,
        // which sits half a tick from the midpoint, and those are the fills that resolve negative, so the rule
        // refuses the situation instead of the price. Zero leaves it off, as every recorded run asks.
        double min_spread_ticks{0.0};
        // The symmetric ceiling: quote only while the touch is narrower than this many ticks. The spread slice's
        // 4+ tick bucket is the fill that resolves negative -- a book that has just widened is a book whose one-tick
        // depth was swept, and quoting into it is taking the falling knife. Zero leaves it off, as every recorded run asks.
        double max_spread_ticks{0.0};
        // The adverse-selection gate: a side is quoted only when the edge that fill would capture also covers what
        // passive fills at that distance from the midpoint have actually cost in this window, as the pipeline
        // measures it from the market's own prints. It is the second term of the inequality a maker lives by —
        // capture >= fee + adverse selection — and unlike the fee it cannot be read off a schedule, so it arrives
        // as an estimate and it is the reason this gate exists rather than a wider `edge_cover_ticks` setting.
        // False leaves it off, and a run that does not ask must behave exactly as it did before the gate existed.
        bool markout_cover{false};
        // Fills of our own that have to resolve before the measured cover is used. Below it the gate covers the fee
        // only, which is what lets it learn: a gate that tightened from the first decision, on no evidence, would
        // refuse everything and never measure anything.
        uint64_t markout_cover_min_samples{20};
        // The asymmetric refresh: when a requote would move a side *towards* the market -- the bid up or the ask down,
        // which is the quote that gets filled badly on a slow link -- that side waits until the fair price has been
        // unchanged for this long, while the retreating side goes out at once. Zero, the default, leaves the symmetric
        // behaviour every recorded run was measured with.
        uint64_t advance_debounce_ms{0};
        // --max-depth-ratio: no rung may be larger than this share of the same side's displayed touch size, and a size above
        // the cap is split into `depth_ladder_max` rungs one tick behind each other. A fixed size on a thin book is adverse
        // selection by construction -- measured 2026-11-26, BLUR at thirteen ticks reads +31.74 bps closed at one contract and
        // +9.32 at a hundred -- so the size is what to size to the book, not the price. Zero, the default, leaves every
        // recorded number where it was.
        double max_depth_ratio{0.0};
        uint64_t depth_ladder_max{4};
        // The expected-value gate of the decision layer. A side is quoted only when the edge that fill would
        // capture, measured from the reference price in ticks, covers the maker fee plus this many extra ticks.
        // The fee in ticks is rate * price / tick_size, which is the same arithmetic the book's measurements
        // report: on the Deribit contract at 2020 prices that is 2.55 ticks, and it is the reason a quote at the
        // touch cannot pay for itself. A zero rate or zero extra ticks leaves the gate off, so every documented
        // run that does not ask for the gate keeps its numbers.
        double maker_fee_rate{0.0};
        // A commission charged for the instrument's own unit, in USD, and the USD value of one price unit in one
        // quantity unit. Both are here because the gate has to see the whole fee: a US share and a listed future
        // are billed per share and per contract with a zero rate, so a gate that only knew the rate would treat
        // those markets as free and quote everything. The tick's USD value is tick_size * multiplier, so the
        // commission in ticks is fee_per_unit / (tick_size * multiplier), which for a hundred dollar share is a
        // third of a tick and for a micro E-mini is half of one.
        double fee_per_unit{0.0};
        double multiplier{1.0};
        // The I1 target-notional size and the I3 budget round in contracts: the engine units in one contract, the
        // venue lot in contracts and the contract's own size (OKX ctVal in tokens, 10 for UP/DNA/NES, 100 for OL; a
        // share-like instrument leaves 1). USD notional of one contract = price * contract_size * multiplier; the
        // multiplier is the futures' USD-per-price-point field and is 1 on the OKX contracts.
        double units_per_contract{1.0};
        uint64_t lot_size{1};
        double contract_size{1.0};
    };

    // The signal block: which reference price the quote is built on, and the flow guards around it.
    struct SignalConfig
    {
        L2SignalMode signal_mode{L2SignalMode::Depth};
        double imbalance_shift{1.0};
        // The depth shift as basis points of the reference price, from --depth-shift-bps; 0 leaves `imbalance_shift`
        // (the fixed tick count) in force, so every recorded run is unchanged.
        double imbalance_shift_bps{0.0};
        // The displayed-imbalance hysteresis (the owner's 2026-12-07 UP direction 4): when the touch's depth imbalance
        // `|bid_size - ask_size| / (bid_size + ask_size)` is at or above `obi_adverse_threshold` (0 = off), the thin
        // side's new quote is placed `obi_adverse_ticks` ticks further from the mid instead of stepping into a thin
        // book a sweep can walk through. It acts at quote placement only -- no resting order is cancelled by it --
        // because the measured lesson is that a microstructure signal used as a cancel trigger buys churn (the wall
        // gate's null at +22 % orders / +23 % cancels; the Hawkes arms' nulls).
        double obi_adverse_threshold{0.0};
        double obi_adverse_ticks{1.0};
        // The B5 top-1 imbalance guard (--obi-cancel-threshold=X; 0 = off, 0<X<=1; replay-only): when the touch's
        // top-1 imbalance `(bid_size - ask_size) / (bid_size + ask_size)` is at or above X the at-risk side is
        // cancelled and withheld -- `imb >= X` suppresses the ask (a bid-heavy touch is an ask a buyer would lift),
        // `imb <= -X` the bid -- for the whole side (adding and reducing quotes alike; B5 removes the at-risk side's
        // fills whichever way the position runs). No hysteresis and no cooldown: the rule is the current view's top
        // only. A resting at-risk order is cancelled on the view the signal fires (the side-specific cancel the
        // directional shield and the #4 retreats use), bypassing the queue-hold refresh, and the side is quoted
        // again at its next normal refresh once the signal clears. Off at zero, so every recorded run stands.
        double obi_cancel_threshold{0.0};
        // The state-conditional inventory tier (the D2 UP 12:30-15:30 arm): when |position|/cap >=
        // `inventory_tier_frac` (0 = off), the center steps `inventory_tier_bps` toward the reducing side -- a step,
        // not the linear skew the as50 cell recorded as a negative control. Every other state keeps the base quotes.
        double inventory_tier_frac{0.0};
        double inventory_tier_bps{0.0};
        double trade_imbalance_shift{1.0};
        // Turns on the two flow guards. It sits next to the mode because it belongs to the signal choice,
        // and it used to be implied by `toxicity_flow_threshold <= 1.0`, a comparison that reads like
        // configuration and is not: the guards were off for every mode whose threshold sits above one, and
        // no setting of the config made that visible. The factory enables it for the flow strategies,
        // which is exactly the set that had it, so behaviour is unchanged and the switch is now readable.
        bool flow_guard{false};
        uint64_t trade_window{32};
        double toxicity_flow_threshold{2.0};
        double weak_flow_threshold{0.9};
        double weak_flow_quote_scale{0.5};
        double weak_flow_spread_shift_ticks{1.0};
        // The single-sided flow bias: when the recent trade imbalance reaches `single_sided_enter` one-sided, the
        // against-flow side is not quoted, and it stays paused until the flow relaxes below `single_sided_exit` --
        // a hysteresis band so a flow hovering near the threshold does not churn the side off and on. Both zero
        // leaves every recorded run unchanged.
        double single_sided_enter{0.0};
        double single_sided_exit{0.0};
        // The Hawkes same-side flow nowcast's arm (the owner's A7 #8): the decay-weighted taker intensity's share. When
        // the buyers' share exceeds `hawkes_ratio`, the ask (the side they would hit) is pulled; when the sellers' share
        // does, the bid. `hawkes_tau_ms` is the decay (the layer-1's ACF scale, 1-3 s). Both 0 leave every recorded run
        // unchanged. The layer-1 evidence: the branching ratio 0.402 (t +22.18), the high-state jump hazard lift
        // +0.186 (t +9.63), the current cooldown intercepting 46.1 % of the jump's immediate volume.
        double hawkes_tau_ms{0.0};
        double hawkes_ratio{0.0};
        // The conditional arm: a pull only when the 1 s mid return already exceeds this many bps (half the cooldown's
        // 12 bps trigger is the registered condition). 0 keeps the unconditional arm.
        double hawkes_move_bps{0.0};
        // The hold arm (the action-shape fix, 2026-12-07): on the crossing print the pulled side is cancelled and
        // re-quoted after this many ms, instead of zeroed on every view until the intensity decays. 0 keeps the
        // recorded arm.
        uint64_t hawkes_hold_ms{0};
        // The wall-persistence gate: when `wall_gate_ms > 0` the reference's depth term is built from the age-weighted
        // credible imbalance instead of the raw one, and `wall_gate_binary` zeroes a level younger than the window
        // instead of weighting it by its age. 0/off is every recorded run (the owner's A7 #3; offline separation
        // -8.8..-11.0 bps, day-clustered t -4.0..-5.2, 2026-12-07).
        uint64_t wall_gate_ms{0};
        bool wall_gate_binary{false};
        // Normalise the gated imbalance by the raw depth sum so the gate can only damp it (the churn arm).
        bool wall_gate_norm_raw{false};
        // From --log-fair-ref (log-only, default off): append the quote reference to `[I1]` as `fair_ref`
        // (price), `fair_shift_ticks` (ticks off the mid) and `fair_imb` (the signed depth imbalance of the
        // configured depth levels that the shift reads). Every recorded line is unchanged while off; the
        // fields are the reference the quote target arithmetic uses, which `price` (the mid) does not show.
        bool log_fair_ref{false};
    };

    // The run's own counters: what each gate skipped, how many exits ran, what the wind-down saw. They are the summary's evidence, mutated by the session rather than set by a run.
    struct CountersConfig
    {
        // Sides refused by the adverse-selection gate, which is the attribution of the same decision.
        uint64_t markout_gate_skips{0};
        uint64_t flatten_orders{0};
        // Views on which the reduce-only exit sent its order, so an arm can say how much of the wind-down it actually ran.
        uint64_t reduce_only_exit_orders{0};
        uint64_t flatten_quantity{0};
        // Decision attribution: sides not quoted because the gate refused them.
        uint64_t edge_gate_skips{0};
        uint64_t min_spread_skips{0};
        uint64_t max_spread_skips{0};
        // Sides held back by the rule above, so a run can say how often it refused to chase.
        uint64_t advance_skips{0};
        // Quotes that took the throttle, so an arm can say the rule fired rather than inferring it from the fills.
        uint64_t throttled_quotes{0};
        // Refreshes taken on each branch, so a run can say how much of its window was toxic rather than only what it did.
        uint64_t toxicity_amends{0};
        uint64_t toxicity_refreshes{0};
        // Views the wind-down was active on, so an arm can be told from a window that never reached its last minutes.
        uint64_t wind_down_views{0};
        // Rungs placed behind the primary by the cap, and the quantity it refused to send at all, for attribution.
        uint64_t depth_capped_rungs{0};
        uint64_t depth_unquoted_quantity{0};
    };
    RiskConfig risk{};
    QuoteConfig quote{};
    SignalConfig signal{};
    CountersConfig counters{};
    // The default-off I1/I2/I3 policy (--target-notional-usd, --delta0-spread, --l5-*, --dyn-budget).
    iteration::PolicyConfig policy{};
    // V2 Module 2 generic depth-adaptive sizing (replay-only, default off): coin-agnostic depth + natural-turnover
    // sizing; see strategy/maker/v2_das.h. Defaults off, so a run that names no --v2-das-* flag keeps the recorded
    // arithmetic bit-for-bit. Live-promotion path: self-contained arithmetic + replay-only flags; promoting means
    // adding schema/profile keys, not new strategy code.
    v2_das::Config v2_das{};
};

// The L2 market maker. Strategies that add behaviour to it derive from it rather than holding one:
// a wrapper has to hand-forward every callback, and a forgotten one changes behaviour silently.
class L2MarketMakerBase : public Strategy
{
   public:
    explicit L2MarketMakerBase(L2MarketMakerBaseConfig config = {}) : config_(config) {}

    std::vector<StrategyOrder> on_top_of_book(const std::string& symbol,
                                              const TopOfBook& top) override
    {
        const double mid = (top.bid_price + top.ask_price) / 2.0;
        last_view_mid_ = mid;
        // The top-of-book path carries no depth term, so the reference is the mid and there is no imbalance to print.
        quote_depth_imbalance_ = 0.0;
        v2_depth_valid_ = false;
        v2_out_ = v2_das::Outputs{};
        reset_v2_h2_state();
        return quote(symbol, top, mid);
    }

    std::vector<StrategyOrder> on_l2_market_view(const L2MarketView& view) override
    {
        // The hold arm's state machine wraps the quote path: on the crossing print the pulled side is cancelled and
        // re-quoted after `hawkes_hold_ms`; while the hold is live its orders are dropped from this view's output.
        // The recorded arm (`hawkes_hold_ms == 0`) is untouched -- the wrapper then adds and removes nothing.
        std::vector<StrategyOrder> orders = quote_view(view);
        if (config_.signal.hawkes_hold_ms > 0 && config_.signal.hawkes_ratio > 0.0 && view.ts > 0)
        {
            const double total = buy_intensity_ + sell_intensity_;
            bool want_sell = false;
            bool want_buy = false;
            if (total > 0.0)
            {
                const double buy_share = buy_intensity_ / total;
                want_sell = buy_share > config_.signal.hawkes_ratio;
                want_buy = buy_share < 1.0 - config_.signal.hawkes_ratio;
            }
            bool move_ok = config_.signal.hawkes_move_bps <= 0.0;
            if (!move_ok && mid_1s_ago_ > 0.0 && last_view_mid_ > 0.0)
                move_ok = std::abs(last_view_mid_ - mid_1s_ago_) / last_view_mid_ * 1e4 >=
                          config_.signal.hawkes_move_bps;
            // The crossing edge: the pull fires when the share rises above the ratio (a new episode), and only then.
            if (want_sell && move_ok && !hawkes_was_above_sell_)
            {
                hawkes_pull_side_ = Side::Sell;
                hawkes_pull_active_ = true;
                hawkes_pull_until_ = view.ts + config_.signal.hawkes_hold_ms;
                request_cancel_side(Side::Sell);
            }
            else if (want_buy && move_ok && !hawkes_was_above_buy_)
            {
                hawkes_pull_side_ = Side::Buy;
                hawkes_pull_active_ = true;
                hawkes_pull_until_ = view.ts + config_.signal.hawkes_hold_ms;
                request_cancel_side(Side::Buy);
            }
            hawkes_was_above_sell_ = want_sell;
            hawkes_was_above_buy_ = want_buy;
            if (hawkes_pull_active_ && view.ts >= hawkes_pull_until_)
                hawkes_pull_active_ = false;
            if (hawkes_pull_active_)
            {
                const Side pulled = hawkes_pull_side_;
                orders.erase(std::remove_if(orders.begin(), orders.end(),
                                            [pulled](const StrategyOrder& order)
                                            { return order.side == pulled; }),
                             orders.end());
            }
        }
        if (kill_mode_ != KillMode::None)
            orders = apply_kill_mode(orders, view);
        return orders;
    }

    // The loss latch's reduce-only mode: the opening side is silent, the closing side keeps quoting clamped to
    // `abs(position_) - pending_close_qty` and leaned in by the configured ticks, and a flat position cancels
    // everything and stays silent. The pipeline's exits_only gate remains the last line, so no order here can flip.
    std::vector<StrategyOrder> apply_kill_mode(std::vector<StrategyOrder> orders, const L2MarketView& view)
    {
        if (kill_mode_ != KillMode::ReduceOnly) return orders;
        if (position_ == 0)
        {
            if (!open_orders_.empty() || cancel_pending_) cancel_pending_ = true;
            return {};
        }
        const bool closing_is_sell = position_ > 0;
        const bool opening_is_sell = !closing_is_sell;
        int64_t pending = 0;
        for (const auto& entry : open_orders_)
            if ((entry.second.side == Side::Sell) == closing_is_sell)
                pending += static_cast<int64_t>(entry.second.quantity);
        int64_t room = std::abs(position_) - pending;
        if (room <= 0) return {};
        for (const auto& entry : open_orders_)
            if ((entry.second.side == Side::Sell) == opening_is_sell)
            {
                request_cancel_side(opening_is_sell ? Side::Sell : Side::Buy);
                break;
            }
        const uint64_t units = clock_units_per_second(last_view_ts_);
        const bool taker_armed =
            config_.risk.reduce_only_taker_after_s > 0.0 && units > 0 && kill_ts_ > 0 &&
            static_cast<double>(last_view_ts_ - std::max<uint64_t>(kill_ts_, last_reduce_ts_)) >
                config_.risk.reduce_only_taker_after_s * static_cast<double>(units);
        std::vector<StrategyOrder> out;
        out.reserve(orders.size());
        for (auto& order : orders)
        {
            if ((order.side == Side::Sell) != closing_is_sell) continue;
            if (room <= 0) break;
            const uint64_t quantity = std::min<uint64_t>(order.quantity, static_cast<uint64_t>(room));
            if (quantity == 0) continue;
            order.quantity = quantity;
            order.reduce_only = true;
            order.post_only = false;
            if (taker_armed)
            {
                const double touch = closing_is_sell ? view.top.bid_price : view.top.ask_price;
                if (touch > 0.0) order.price = touch;
                order.time_in_force = TimeInForce::Ioc;
            }
            else if (config_.risk.reduce_only_offset_ticks > 0.0 && order.price > 0.0)
            {
                const double offset = config_.risk.reduce_only_offset_ticks * config_.quote.tick_size;
                order.price = closing_is_sell ? order.price - offset : order.price + offset;
                if (order.price <= 0.0) continue;
            }
            room -= static_cast<int64_t>(quantity);
            out.push_back(order);
        }
        return out;
    }

    // The quote path proper: what the per-view decision builds. Split out so the hold arm can cancel and drop the
    // pulled side's orders after it.
    std::vector<StrategyOrder> quote_view(const L2MarketView& view)
    {
        // The view's clock is the one the debounce measures with: a strategy only acts on a market event, so the
        // event's own timestamp is when this decision was taken.
        if (config_.signal.hawkes_move_bps > 0.0 && view.ts > 0)
        {
            // The conditional arm's witness: the previous view's mid becomes "about a second ago" once the clock has
            // advanced by a second, so the arm sees the 1 s return without keeping a ring of mids.
            if (mid_1s_ts_ == 0 || view.ts >= mid_1s_ts_ + 1000)
            {
                if (last_view_mid_ > 0.0) mid_1s_ago_ = last_view_mid_;
                mid_1s_ts_ = view.ts;
            }
        }
        // NES native Phase 0: advance the activity aging clock / ∫u dt budget against the previous view's timestamp
        // before last_view_ts_ moves to this view. With the new clocks off this returns immediately.
        update_aging_clocks(view);
        last_view_ts_ = view.ts;
        last_view_mid_ = (view.top.bid_price + view.top.ask_price) / 2.0;
        if (view.top.bid_price <= 0.0 || view.top.ask_price <= 0.0)
        {
            quote_depth_imbalance_ = 0.0;
            v2_depth_valid_ = false;
            v2_out_ = v2_das::Outputs{};
            reset_v2_h2_state();
            return quote(view.symbol.str(), view.top, 0.0);
        }
        // Record the reference this view's quote target reads, and the imbalance behind it, for the `[I1]`
        // fair-reference fields (`--log-fair-ref`). They are the values `fair_price` just used, not a recomputation.
        const double fair = fair_price(view);
        quote_depth_imbalance_ = signal_depth_imbalance(view);
        note_v2_state(view);
        return quote(view.symbol.str(), view.top, fair);
    }

    void on_market_trade(const MarketTrade& trade) override
    {
        if (trade.aggressor_side != Side::Buy && trade.aggressor_side != Side::Sell) return;
        if (config_.signal.hawkes_ratio > 0.0 && config_.signal.hawkes_tau_ms > 0.0)
        {
            const uint64_t ts = trade.ts;
            if (intensity_ts_ > 0 && ts > intensity_ts_)
            {
                const double decay = std::exp(-static_cast<double>(ts - intensity_ts_) /
                                              config_.signal.hawkes_tau_ms);
                buy_intensity_ *= decay;
                sell_intensity_ *= decay;
            }
            if (ts > intensity_ts_) intensity_ts_ = ts;
            if (trade.aggressor_side == Side::Buy) buy_intensity_ += static_cast<double>(trade.quantity);
            else sell_intensity_ += static_cast<double>(trade.quantity);
        }
        // NES native Phase 0 activity/turnover clock: traded-notional proxy (price x quantity, scale-free in the
        // ratio) for the short-window vs median-window rate. Only recorded when an activity clock is configured, so a
        // default run allocates nothing.
        if (uses_activity_clock())
        {
            if (!activity_trades_.empty() && trade.ts < activity_trades_.back().first) activity_ordered_ = false;
            activity_trades_.emplace_back(trade.ts, trade.price * static_cast<double>(trade.quantity));
        }
        recent_trades_.push_back({trade.aggressor_side, trade.quantity});
        if (trade.aggressor_side == Side::Buy)
            buy_volume_ += trade.quantity;
        else
            sell_volume_ += trade.quantity;
        while (recent_trades_.size() > config_.signal.trade_window)
        {
            const auto stale_trade = recent_trades_.front();
            recent_trades_.pop_front();
            if (stale_trade.side == Side::Buy)
                buy_volume_ = buy_volume_ > stale_trade.quantity
                                   ? buy_volume_ - stale_trade.quantity
                                   : 0;
            else
                sell_volume_ = sell_volume_ > stale_trade.quantity
                                   ? sell_volume_ - stale_trade.quantity
                                   : 0;
        }
        note_v2_trade(trade);
    }

    void on_queue_activity(Side side, uint64_t consumed_quantity) override
    {
        queue_activity_ += consumed_quantity;
        if (side == Side::Buy)
        {
            metrics_.buy_queue_consumed += consumed_quantity;
        }
        else if (side == Side::Sell)
        {
            metrics_.sell_queue_consumed += consumed_quantity;
        }
    }

    void on_order_submitted(const StrategyOrder& order) override
    {
        open_orders_[order.order_id] = order;
        // What the order was sent for, which the working record no longer knows once it has filled: an amend carries the
        // *total* quantity, because the venue recomputes the remainder from what it has already filled. Sending the
        // remainder instead makes `quantity - filled` zero or negative at the venue, which declines the amend -- and the
        // refusal is a terminal report, so the strategy would forget an order that is still resting.
        order_totals_[order.order_id] = order.quantity;
        submitted_orders_.note(order.order_id);
        // The flatten's reduce-only order is the only one whose completion gates another submission: while it is
        // outstanding the band's next excess must not be sent (see the flatten branch).
        if (order.reduce_only)
        {
            flatten_pending_ = true;
            flatten_order_id_ = order.order_id;
        }
        metrics_.submitted_quantity += order.quantity;
        ++metrics_.quote_count;
        if (order.side == Side::Buy)
            ++metrics_.buy_quote_count;
        else if (order.side == Side::Sell)
            ++metrics_.sell_quote_count;
    }

    std::vector<uint64_t> cancel_requests() override
    {
        const bool any_side = cancel_side_pending_bid_ || cancel_side_pending_ask_;
        if (!cancel_pending_ && !any_side) return {};
        std::vector<uint64_t> order_ids;
        order_ids.reserve(open_orders_.size());
        for (const auto& entry : open_orders_)
        {
            // The directional pull: only the side that is being shielded is cancelled, so the other side keeps its
            // resting quotes and can still catch the refill after the sweep.
            if (!cancel_pending_ &&
                !(entry.second.side == Side::Buy && cancel_side_pending_bid_) &&
                !(entry.second.side == Side::Sell && cancel_side_pending_ask_))
                continue;
            // An order whose cancel this strategy has already asked for is not asked for again: the pipeline's
            // ledger refuses the duplicate (`begin_cancel` returns false until the order ends), so a second request
            // cannot reach the venue and only multiplies `cancel_count`. The live NES window of 2026-12-02 read
            // `cancel_count=22081` against `quote_count=4` -- one order whose cancel answer never arrived, re-asked
            // on every view for three hours. The bound is the ledger's, one request per order.
            if (cancel_requested_.count(entry.first) != 0) continue;
            // An order that is being moved in place is not pulled: the amend is the requote.
            const bool amended = std::any_of(amend_requests_.begin(), amend_requests_.end(),
                                             [&entry](const AmendRequest& request)
                                             { return request.order_id == entry.first; });
            if (!amended) order_ids.push_back(entry.first);
        }
        cancel_pending_ = false;
        cancel_side_pending_bid_ = false;
        cancel_side_pending_ask_ = false;
        for (const uint64_t order_id : order_ids) cancel_requested_.insert(order_id);
        metrics_.cancel_count += order_ids.size();
        return order_ids;
    }

    std::vector<AmendRequest> amend_requests() override
    {
        std::vector<AmendRequest> pending;
        pending.swap(amend_requests_);
        return pending;
    }

    void request_cancel_all()
    {
        cancel_pending_ = !open_orders_.empty();
    }

    // The directional pull: cancel the working orders on one side only, so the other side keeps quoting. The in-flight
    // orders are in `open_orders_` from the submit, so a cancel asked before the venue ack is queued by the pipeline's
    // ledger (`apply_pending_cancels`) instead of refused -- the shield must not leave a naked quote behind the ack.
    void request_cancel_side(Side side)
    {
        if (open_orders_.empty()) return;
        if (side == Side::Buy)
            cancel_side_pending_bid_ = true;
        else if (side == Side::Sell)
            cancel_side_pending_ask_ = true;
    }

    int64_t net_position() const override
    {
        return position_;
    }

    std::size_t working_order_count() const override
    {
        return open_orders_.size();
    }

    // The heartbeat's view of the quote lifecycle: a working order whose cancel has been asked for and has not
    // ended is what a new quote waits behind, so that is the pause. `cancel_requested_` is erased on the terminal
    // report, so the count returns to zero the moment the venue (or the matcher) answers the cancel.
    QuoteState quote_state() const override
    {
        QuoteState state;
        state.pending_cancel_orders = cancel_requested_.size();
        return state;
    }

    StrategyMetrics metrics() const override
    {
        auto result = metrics_;
        result.available = true;
        // The asymmetric refresh's own counter: sides the advance debounce held back while the fair was still moving.
        result.advance_skips = config_.counters.advance_skips;
        // The switch's two branches, so a run can say how much of its window was toxic rather than only what it did.
        result.toxicity_amends = config_.counters.toxicity_amends;
        result.toxicity_refreshes = config_.counters.toxicity_refreshes;
        // P1-1a/1b latches (replay-only, default off): the enabled bits make [STRATEGY_METRICS] print their counters
        // only for an arm that named the flag, so the default-off line stays character for character unchanged.
        result.close_give_enabled = config_.risk.close_give_ct_on > 0;
        result.close_give_events = close_give_events_;
        result.close_give_views = close_give_views_;
        result.cancel_adds_enabled = config_.risk.cancel_adds_ct_on > 0;
        result.cancel_adds_events = cancel_adds_events_;
        result.cancel_adds_views = cancel_adds_views_;
        result.cancel_adds_orders = cancel_adds_orders_;
        return result;
    }

    // The pipeline resolves what the market's own prints were worth to a passive fill and pushes the running
    // estimate here. Storing it is all this does: the decision reads it when it prices a quote, which is the
    // moment the distance from the midpoint is known.
    void on_markout_estimate(const MarkoutEstimate& estimate) override
    {
        markout_estimate_ = estimate;
    }

    void on_order_update(const ExecutionReport& report) override
    {
        if (is_terminal(report.exec_type))
        {
            // The gate is keyed by the flatten's own id, not by the working set: a fill that arrives after the order has
            // left the set still ends the reduction the gate is waiting on.
            if (report.order_id == flatten_order_id_)
            {
                flatten_pending_ = false;
                flatten_order_id_ = 0;
            }
            open_orders_.erase(report.order_id);
            order_totals_.erase(report.order_id);
            // The ending releases the one-request-per-order record with the order itself; an id is never reused.
            cancel_requested_.erase(report.order_id);
            return;
        }
        if (report.exec_type != ExecType::Trade) return;

        auto order = open_orders_.find(report.order_id);
        // A fill can arrive once its order has left the working set: a live venue answers a cancel for an order it
        // has already filled with a rejection and sends the fill after it, and the close-out's cancel sweep is where
        // the demo hit it. The id the order was submitted under is what makes the fill ours -- the account books it
        // either way -- so the position moves and only the working-quantity bookkeeping is skipped. A fill for an id
        // this process never submitted is still ignored, which is what a resumed session sees.
        if (order == open_orders_.end() && !submitted_orders_.knows(report.order_id)) return;
        // The volume-weighted entry of the carried position, kept beside the position itself: the wind-down's condition
        // asks whether this tail is marked against us, and a position without its entry cannot answer. The arithmetic is
        // trend_l2's -- a crossing fill resets it, a reducing fill leaves the entry of what remains alone.
        const int64_t execution = static_cast<int64_t>(report.executed_quantity());
        const int64_t signed_quantity = report.side == exchange::Side::Buy ? execution : -execution;
        const int64_t previous = position_;
        position_ += signed_quantity;
        if (std::abs(position_) < std::abs(previous)) last_reduce_ts_ = last_view_ts_;
        if (previous == 0 || (previous > 0) != (position_ > 0))
        {
            average_entry_ = report.price;
            position_opened_ts_ = last_view_ts_;
            aging_taker_active_ = false;
            // The exit-size rule's slow state starts here: a crossing fill is a new risk and resets the episode mid,
            // which is the same boundary the replay's episode table uses.
            episode_start_mid_ = last_view_mid_ > 0.0 ? last_view_mid_ : report.price;
        }
        else if ((previous > 0 && signed_quantity > 0) || (previous < 0 && signed_quantity < 0))
        {
            const double before = static_cast<double>(previous < 0 ? -previous : previous);
            const double added = static_cast<double>(execution);
            average_entry_ = (average_entry_ * before + report.price * added) / (before + added);
        }
        if (position_ == 0)
        {
            average_entry_ = 0.0;
            position_opened_ts_ = 0;
            episode_start_mid_ = 0.0;
        }
        metrics_.filled_quantity += report.executed_quantity();
        ++metrics_.fill_count;
        metrics_.fees_paid += report.fee;
        if (report.side == exchange::Side::Buy)
            ++metrics_.buy_fill_count;
        else
            ++metrics_.sell_fill_count;
        if (order == open_orders_.end()) return;
        order->second.quantity = order->second.quantity > report.executed_quantity()
                         ? order->second.quantity - report.executed_quantity()
                                     : 0;
        if (order->second.quantity == 0) open_orders_.erase(order);
    }

   private:
    double trade_imbalance() const
    {
        const uint64_t total_volume = buy_volume_ + sell_volume_;
        if (total_volume == 0) return 0.0;
        return static_cast<double>(buy_volume_) / static_cast<double>(total_volume) * 2.0 - 1.0;
    }

    // The top-1 touch imbalance the B5 guard reads: `(bid_size - ask_size) / (bid_size + ask_size)`, 0 for an empty
    // touch. `top.bid_size`/`ask_size` are the best level's total displayed quantity (not cumulative depth), the same
    // quantity the displayed-imbalance hysteresis uses in `target_prices`.
    static double touch_imbalance(const TopOfBook& top)
    {
        const double touch = static_cast<double>(top.bid_size) + static_cast<double>(top.ask_size);
        if (touch <= 0.0) return 0.0;
        return (static_cast<double>(top.bid_size) - static_cast<double>(top.ask_size)) / touch;
    }

    // Whether the working set holds any order on this side; the guard's onset cancel and the amend skip both read it.
    bool has_working_order(Side side) const
    {
        return std::any_of(open_orders_.begin(), open_orders_.end(),
                           [side](const auto& entry) { return entry.second.side == side; });
    }

   protected:
    // The state the amend's toxicity switch reads. The flow half lives here because the base owns the trade window; a
    // derived strategy that has a faster signal of its own -- `ActiveL2MarketMaker`'s short-window range -- adds it to
    // this one rather than replacing it, so a run gets both triggers with one flag.
    virtual bool toxicity_state() const
    {
        return config_.quote.toxicity_imbalance <= 1.0 &&
               std::abs(trade_imbalance()) >= config_.quote.toxicity_imbalance;
    }

    // The #4 retreat hook: the active maker's jump freeze and depth-depletion retreat are its own clocks, and the
    // exit-size rule asks them here so its slow-state half cannot hold the exit back on a fast one-sided tape. False in
    // the base and in every route that does not use the active class.
    virtual bool protective_retreat_active() const { return false; }
    // The drift-state hook: the active maker's jump gate is its own state; true = a jump trigger fired on either side
    // inside the frozen 30 s window. False in the base, so the state-routed machine is inert outside the active class.
    virtual bool drift_state_active() const { return false; }

    // The B2 dwell state: the cap is eligible only while the reference price has been strictly above the high-price
    // short cap's threshold at every observed quote view for at least `high_price_short_cap_dwell_ms`. The state is
    // updated at the top of `quote_active` (before any early return) so the timer measures observed continuous time
    // above the threshold, not only the views that reach the cap block; a view at or below the threshold resets it.
    // `dwell_ms == 0` leaves the B1 instantaneous rule exactly as it was.
    void update_high_price_short_cap_state(double ref_price)
    {
        const double threshold = config_.risk.high_price_short_cap_price;
        if (config_.risk.high_price_short_cap_frac <= 0.0 || threshold <= 0.0 || ref_price <= threshold)
        {
            high_price_above_ts_ = 0;
            high_price_short_cap_ready_ = false;
            return;
        }
        const uint64_t now = last_view_ts_;
        if (config_.risk.high_price_short_cap_dwell_ms == 0)
        {
            high_price_above_ts_ = now;
            high_price_short_cap_ready_ = true;
            return;
        }
        if (now == 0)
        {
            high_price_short_cap_ready_ = false;
            return;
        }
        if (high_price_above_ts_ == 0 || now < high_price_above_ts_) high_price_above_ts_ = now;
        const uint64_t units = clock_units_per_second(now);
        const uint64_t dwell_units =
            config_.risk.high_price_short_cap_dwell_ms * units / 1'000ULL;
        high_price_short_cap_ready_ = dwell_units == 0 || (now - high_price_above_ts_) >= dwell_units;
    }

    // How far into the wind-down the view is: 0 before it starts, 1 at `wind_down_end_minute`, linear between the two.
    // The clock is the view's own -- milliseconds on an OKX cut, microseconds on the Deribit fixtures -- and the
    // wall-clock second is what the end is named in, so the conversion goes through `clock_units_per_second` rather than
    // a constant: the last time a duration was compared against a raw timestamp in this tree, a 40 ms debounce became
    // forty seconds of book time (measured 2026-11-26).
    double wind_down_progress() const
    {
        if (config_.risk.wind_down_skew_minutes == 0 || config_.risk.wind_down_end_minute <= 0.0 ||
            last_view_ts_ == 0)
            return 0.0;
        // The condition, before the clock: a tail the market has marked in our favour is left to settle, because closing
        // it gives up that mark -- the difference the ten-contract arm measured (settled +11.33 with no skew, -5.43 with
        // it). Only an adverse tail is worked, and "adverse" is the position's own mark in bps of the mid.
        if (config_.risk.wind_down_adverse_bps > 0.0 &&
            open_pnl_bps() > -config_.risk.wind_down_adverse_bps)
            return 0.0;
        const uint64_t units = clock_units_per_second(last_view_ts_);
        if (units == 0) return 0.0;
        const double second_of_day =
            static_cast<double>((last_view_ts_ / units) % 86'400ULL);
        const double end = config_.risk.wind_down_end_minute * 60.0;
        const double start = end - 60.0 * static_cast<double>(config_.risk.wind_down_skew_minutes);
        if (second_of_day <= start) return 0.0;
        if (second_of_day >= end) return 1.0;
        return (second_of_day - start) / (end - start);
    }

    // The session's own remaining fraction, 1 at `session_start_minute` and 0 at `wind_down_end_minute`: the `(T - t)` a
    // time-decaying skew is proportional to. The clock is the view's and the bounds are wall-clock minutes of the UTC day,
    // so the conversion goes through `clock_units_per_second` for the reason the wind-down's does. Only the -1 sentinel
    // means "no start named": `--session-start=00:00` is a valid midnight start and must bind the finite-session clock.
    double session_remaining_fraction() const
    {
        if (config_.risk.as_skew_bps == 0.0 || config_.risk.session_start_minute < 0.0 ||
            config_.risk.wind_down_end_minute <= 0.0 || last_view_ts_ == 0)
            return 0.0;
        const uint64_t units = clock_units_per_second(last_view_ts_);
        if (units == 0) return 0.0;
        const double second_of_day = static_cast<double>((last_view_ts_ / units) % 86'400ULL);
        const double end = config_.risk.wind_down_end_minute * 60.0;
        const double start = config_.risk.session_start_minute * 60.0;
        if (end <= start) return 0.0;
        const double fraction = (end - second_of_day) / (end - start);
        return std::min(1.0, std::max(0.0, fraction));
    }

    // How the carried position is marked, in bps of the last mid: positive is in our favour. Zero when flat, which makes
    // the condition above false for a run with nothing to work.
    double open_pnl_bps() const
    {
        const double mid = last_view_mid_ > 0.0 ? last_view_mid_ : last_fair_price_;
        if (position_ == 0 || average_entry_ <= 0.0 || mid <= 0.0) return 0.0;
        const double move = position_ > 0 ? mid - average_entry_ : average_entry_ - mid;
        return move / mid * 1e4;
    }

    // The carried episode's adverse displacement in ticks: how far the mid has moved against the position since the
    // fill that opened or crossed into it. Positive is against us; zero when flat. This is the exit-size rule's slow
    // state -- a 24-minute drift barely moves the 300 ms #4 latch, but it is exactly what this reads.
    double episode_adverse_ticks() const
    {
        if (position_ == 0 || episode_start_mid_ <= 0.0 || last_view_mid_ <= 0.0 || config_.quote.tick_size <= 0.0)
            return 0.0;
        const double move = position_ > 0 ? episode_start_mid_ - last_view_mid_ : last_view_mid_ - episode_start_mid_;
        return move / config_.quote.tick_size;
    }

    // How long the carried position has been open, in seconds, on the view's own clock; 0 when flat or the timer is off.
    // This is the hold-timer's age: a position past `max_hold_seconds` is a stale tail the closing side should shed.
    double hold_age_seconds() const
    {
        if (config_.risk.max_hold_seconds <= 0.0 || position_ == 0 || position_opened_ts_ == 0 || last_view_ts_ == 0)
            return 0.0;
        const uint64_t units = clock_units_per_second(last_view_ts_);
        if (units == 0) return 0.0;
        return static_cast<double>(last_view_ts_ - position_opened_ts_) / static_cast<double>(units);
    }

    // The aging clock: seconds since the last reduction while a position is carried, or since it opened if no
    // reduction has happened yet; 0 when flat or when no aging phase is named.
    double aging_age_seconds() const
    {
        if (position_ == 0 || last_view_ts_ == 0) return 0.0;
        if (config_.risk.aging_add_stop_s <= 0.0 && config_.risk.aging_add_stop_diffusion_k <= 0.0 &&
            config_.risk.aging_add_stop_tick_scale.empty() && config_.risk.aging_walk_s <= 0.0 &&
            config_.risk.aging_taker_s <= 0.0)
            return 0.0;
        // NES native Phase 0: --aging-add-stop-clock=activity returns the turnover-scaled integral (∫ r dt since the
        // anchor, accumulated in update_aging_clocks); the default wall clock is the recorded arithmetic below.
        if (config_.risk.aging_add_stop_clock == "activity") return aging_activity_s_;
        const uint64_t since = last_reduce_ts_ > 0 ? last_reduce_ts_ : position_opened_ts_;
        if (since == 0) return 0.0;
        const uint64_t units = clock_units_per_second(last_view_ts_);
        if (units == 0) return 0.0;
        return static_cast<double>(last_view_ts_ - since) / static_cast<double>(units);
    }

    // The aging add-stop threshold in force for this view (seconds; 0 = no add-stop).  The distance-scaled window
    // (--aging-add-stop-tick-scale) and the diffusion clock (--aging-add-stop-diffusion-k) replace the static
    // --aging-add-stop-s threshold; with neither named this is the static value (default-off bit-identical).
    double aging_add_stop_threshold_seconds(const std::string& symbol, const TopOfBook& top) const
    {
        if (!config_.risk.aging_add_stop_tick_scale.empty())
        {
            const double ref_price = 0.5 * (top.bid_price + top.ask_price);
            const double tick_bps = iteration::tick_bps_at(config_.quote.tick_size, ref_price);
            const double d_actual = iteration::aging_effective_distance_bps(config_.quote.base_spread_bps, tick_bps,
                                                      config_.quote.explicit_venue_tick ? 1.0 : 2.0);
            return iteration::aging_tick_scaled_tau_s(config_.risk.aging_add_stop_s, config_.quote.base_spread_bps,
                                                      d_actual, config_.risk.aging_add_stop_max_s,
                                                      config_.risk.aging_add_stop_tick_scale == "sqrt");
        }
        if (!(config_.risk.aging_add_stop_diffusion_k > 0.0)) return config_.risk.aging_add_stop_s;
        const double ref_price = 0.5 * (top.bid_price + top.ask_price);
        const double tick_bps = iteration::tick_bps_at(config_.quote.tick_size, ref_price);
        const double d_eff = iteration::aging_effective_distance_bps(config_.quote.base_spread_bps, tick_bps,
                                                      config_.quote.explicit_venue_tick ? 1.0 : 2.0);
        const double sigma_short = shadow_ != nullptr ? shadow_->sigma_short_bps(symbol) : 0.0;
        const double sigma_min = (std::isfinite(sigma_short) && sigma_short > 0.0) ? sigma_short * std::sqrt(60.0) : 0.0;
        return iteration::aging_diffusion_tau_s(config_.risk.aging_add_stop_diffusion_k, d_eff, sigma_min,
                                               config_.risk.aging_add_stop_min_s, config_.risk.aging_add_stop_max_s);
    }

    bool uses_activity_clock() const
    {
        return config_.risk.aging_add_stop_clock == "activity" ||
               (config_.risk.aging_budget_u_s > 0.0 && config_.risk.aging_budget_clock == "activity");
    }

    // Turnover rate at `now_ts` on the view clock: short-window traded-notional proxy over the rolling median of
    // short-window bucket totals across the median window, clamped [lo, hi].  Trades older than the median window are
    // dropped; an empty book runs at lo; trades in the short window with no median yet run at hi.
    //
    // fix/activity-clock-perf: the rate used to be recomputed by scanning the whole 900 s ring twice on every view
    // (short sum + 15 buckets with a division per trade) and sorting the bucket sums.  A view is one depth event
    // (11-22: 1.67M views, avg 28.3k trades in the window, max 94k), so 11-22 was ~95e9 double scans (~700-900 s CPU)
    // and timed out at 900 s under R4 load; cb_ba600 (aging_budget_clock=activity) missed the crash days for the same
    // reason.  The rate is restored bit-exactly (same naive sums in the same order, same boundaries, median, clamp):
    //   * trades are appended to a flat vector; the old deque front is activity_head_;
    //   * the 15 age buckets are contiguous index ranges (trades arrive in time order): bucket j covers
    //     [first[j], first[j+1]).  At each view the boundaries only move forward: crossing k*short_s moves the front
    //     of bucket n-k into bucket n-k-1 (first[n-k]++), and the oldest bucket drops age > med_u.  A long-double
    //     running sum and Σ|v| are kept per bucket (O(1) per moved trade);
    //   * the short sum is over [short_first, total): appended trades add at the back (exact naive extension); only a
    //     front pop recomputes it;
    //   * sorting the running approximations and checking a conservative error bound proves the old sorted order
    //     around the middle rank.  Only the middle bucket(s) are summed naively over their contiguous range in the
    //     old front-to-back order, so the median is the old double.  When the bound cannot prove the order (ties,
    //     empty/near-empty buckets, out-of-order tape) the old full scan is used; it also runs while the median
    //     window is still filling.
    double activity_rate_at(uint64_t now_ts, uint64_t units)
    {
        const double lo = config_.risk.aging_activity_lo;
        const double hi = config_.risk.aging_activity_hi;
        if (units == 0 || activity_trades_.empty()) return iteration::activity_clock_rate(0.0, 0.0, lo, hi);
        const uint64_t short_u = static_cast<uint64_t>(std::llround(config_.risk.aging_activity_short_s * units));
        const uint64_t med_u = static_cast<uint64_t>(std::llround(config_.risk.aging_activity_median_s * units));
        if (short_u == 0 || med_u < short_u) return iteration::activity_clock_rate(0.0, 0.0, lo, hi);
        const std::size_t n = std::max<std::size_t>(1, (med_u + short_u - 1) / short_u);
        const uint64_t window_u = static_cast<uint64_t>(n) * short_u;
        const std::size_t total = activity_trades_.size();
        const auto old_scan = [&]() -> double
        {
            const uint64_t start = now_ts > window_u ? now_ts - window_u : 0;
            double short_sum = 0.0;
            for (std::size_t i = activity_head_; i < total; ++i)
                if (activity_trades_[i].first + short_u > now_ts) short_sum += activity_trades_[i].second;
            std::vector<double> buckets(n, 0.0);
            for (std::size_t i = activity_head_; i < total; ++i)
            {
                const auto& tr = activity_trades_[i];
                if (tr.first < start || tr.first > now_ts) continue;
                const std::size_t idx = std::min<std::size_t>(n - 1, (tr.first - start) / short_u);
                buckets[idx] += tr.second;
            }
            std::sort(buckets.begin(), buckets.end());
            const double median = n % 2 == 1 ? buckets[n / 2] : 0.5 * (buckets[n / 2 - 1] + buckets[n / 2]);
            return iteration::activity_clock_rate(short_sum, median, lo, hi);
        };
        if (activity_bucket_first_.size() != n)
        {
            activity_bucket_first_.assign(n, 0);
            activity_bucket_approx_.assign(n, 0.0L);
            activity_bucket_abs_.assign(n, 0.0L);
            activity_short_first_ = 0;
            activity_short_sum_ = 0.0;
            activity_incremental_ = false;
            activity_arrived_ = 0;
            activity_head_ = 0;
        }
        // Drop trades older than the median window exactly where the old deque popped them.
        while (activity_head_ < total && now_ts > med_u &&
               activity_trades_[activity_head_].first < now_ts - med_u)
            ++activity_head_;
        if (!activity_ordered_) return old_scan();
        // While the median window is still filling the windows are small: keep the original scan.
        if (now_ts < window_u) return old_scan();
        if (!activity_incremental_)
        {
            // First view at/after the full median window: build the bucket boundaries and sums from the trades still
            // in the window.  One old scan here returns the exact rate; every later view is incremental.
            const uint64_t start = now_ts - window_u;
            activity_bucket_first_.assign(n, activity_head_);
            std::size_t bi = activity_head_;
            for (std::size_t j = 1; j < n; ++j)
            {
                const uint64_t bnd = start + j * short_u;
                while (bi < total && activity_trades_[bi].first < bnd) ++bi;
                activity_bucket_first_[j] = bi;
            }
            for (std::size_t j = 0; j < n; ++j)
            {
                const std::size_t e = (j + 1 < n) ? activity_bucket_first_[j + 1] : total;
                for (std::size_t i = activity_bucket_first_[j]; i < e; ++i)
                {
                    const long double v = static_cast<long double>(activity_trades_[i].second);
                    activity_bucket_approx_[j] += v;
                    activity_bucket_abs_[j] += std::fabs(v);
                }
            }
            activity_short_first_ = activity_head_;
            while (activity_short_first_ < total && activity_trades_[activity_short_first_].first + short_u <= now_ts)
                ++activity_short_first_;
            activity_short_sum_ = 0.0;
            for (std::size_t i = activity_short_first_; i < total; ++i)
                activity_short_sum_ += activity_trades_[i].second;
            activity_arrived_ = total;
            activity_incremental_ = true;
            return old_scan();
        }
        // Arrivals: bucket n-1 extends to the new end; add to its running sum and |v| sum.
        if (total > activity_arrived_)
        {
            for (std::size_t i = activity_arrived_; i < total; ++i)
            {
                const long double v = static_cast<long double>(activity_trades_[i].second);
                activity_bucket_approx_[n - 1] += v;
                activity_bucket_abs_[n - 1] += std::fabs(v);
            }
        }
        // Short window: age >= short_s leaves.  Appends only extend the old naive sum; a front pop recomputes it.
        const std::size_t old_short_first = activity_short_first_;
        while (activity_short_first_ < total &&
               activity_trades_[activity_short_first_].first + short_u <= now_ts)
            ++activity_short_first_;
        if (activity_short_first_ != old_short_first)
        {
            activity_short_sum_ = 0.0;
            for (std::size_t i = activity_short_first_; i < total; ++i)
                activity_short_sum_ += activity_trades_[i].second;
        }
        else if (total > activity_arrived_)
        {
            for (std::size_t i = activity_arrived_; i < total; ++i)
                activity_short_sum_ += activity_trades_[i].second;
        }
        // Age buckets: crossing k*short_s moves the front of bucket n-k to n-k-1 (the last bucket leaves when the
        // median window expires, age > med_u).  first[n-k]++ also extends bucket n-k-1's range.
        for (std::size_t k = 1; k <= n; ++k)
        {
            const std::size_t src = n - k;
            const uint64_t bound_u = (k == n) ? med_u : k * short_u;
            const std::size_t end = (src + 1 < n) ? activity_bucket_first_[src + 1] : total;
            while (activity_bucket_first_[src] < end &&
                   activity_trades_[activity_bucket_first_[src]].first + bound_u < now_ts)
            {
                const std::size_t i = activity_bucket_first_[src];
                const long double v = static_cast<long double>(activity_trades_[i].second);
                activity_bucket_approx_[src] -= v;
                if (src > 0)
                {
                    activity_bucket_approx_[src - 1] += v;
                    activity_bucket_abs_[src - 1] += std::fabs(v);
                }
                ++activity_bucket_first_[src];
            }
        }
        activity_arrived_ = total;
        activity_head_ = activity_bucket_first_[0];
        // Rank the buckets by their running approximations.  The error bound covers the long-double running sum
        // over the day plus the old naive double sum; a strict gap at and around the middle rank proves the old
        // sorted order there, so the middle bucket(s) are the old ones.
        const std::size_t m = n / 2;
        const std::size_t rank_lo = (n % 2 == 1) ? m : m - 1;
        const std::size_t rank_hi = m;
        std::vector<std::size_t> order(n);
        for (std::size_t i = 0; i < n; ++i) order[i] = i;
        std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b)
                  { return activity_bucket_approx_[a] < activity_bucket_approx_[b]; });
        const auto bucket_size = [&](std::size_t i) -> std::size_t
        {
            const std::size_t e = (i + 1 < n) ? activity_bucket_first_[i + 1] : total;
            return e > activity_bucket_first_[i] ? e - activity_bucket_first_[i] : 0;
        };
        // Error bound: the old naive sum of k doubles is within k*u*sum (u = 2^-53, 1.11e-16) of the exact sum, and
        // the long-double running sum is within ~2*T*u_ld*sum of it (u_ld = 2^-64); abs >= the current sum and
        // abs >= sum of all values ever added, so (4e-16*k + 1e-12)*abs + 1e-6 covers both with margin.
        const auto err = [&](std::size_t i)
        {
            const long double sz = static_cast<long double>(bucket_size(i));
            return (1e-12L + 4e-16L * sz) * activity_bucket_abs_[i] + 1e-6L +
                   1e-12L * std::fabs(activity_bucket_approx_[i]);
        };
        bool order_ok = true;
        if (rank_lo != rank_hi)
            order_ok = activity_bucket_approx_[order[rank_hi]] - activity_bucket_approx_[order[rank_lo]] >
                       err(order[rank_lo]) + err(order[rank_hi]) + 1e-9L;
        for (std::size_t r = 0; order_ok && r < rank_lo; ++r)
            order_ok = activity_bucket_approx_[order[rank_lo]] - activity_bucket_approx_[order[r]] >
                       err(order[rank_lo]) + err(order[r]) + 1e-9L;
        for (std::size_t r = rank_hi + 1; order_ok && r < n; ++r)
            order_ok = activity_bucket_approx_[order[r]] - activity_bucket_approx_[order[rank_hi]] >
                       err(order[rank_hi]) + err(order[r]) + 1e-9L;
        if (!order_ok) return old_scan();
        const auto naive_bucket = [&](std::size_t j) -> double
        {
            const std::size_t e = (j + 1 < n) ? activity_bucket_first_[j + 1] : total;
            double s = 0.0;
            for (std::size_t i = activity_bucket_first_[j]; i < e; ++i) s += activity_trades_[i].second;
            return s;
        };
        const double median = (n % 2 == 1)
                                  ? naive_bucket(order[m])
                                  : 0.5 * (naive_bucket(order[m - 1]) + naive_bucket(order[m]));
        return iteration::activity_clock_rate(activity_short_sum_, median, lo, hi);
    }

    // Advance the activity aging clock and the ∫u dt position-time budget by this view's dt; called once per view
    // before the quote build.  With the new flags off it is not called into until after the early return.
    void update_aging_clocks(const L2MarketView& view)
    {
        const bool aging_activity = config_.risk.aging_add_stop_clock == "activity";
        const bool budget_on = config_.risk.aging_budget_u_s > 0.0;
        if ((!aging_activity && !budget_on) || view.ts == 0 || last_view_ts_ == 0 || view.ts <= last_view_ts_) return;
        const uint64_t units = clock_units_per_second(view.ts);
        if (units == 0) return;
        const uint64_t anchor = last_reduce_ts_ > 0 ? last_reduce_ts_ : position_opened_ts_;
        const bool active = position_ != 0 && anchor != 0;
        if (aging_activity)
        {
            if (!active)
            {
                aging_activity_s_ = 0.0;
                aging_activity_ts_ = 0;
                aging_activity_anchor_ = 0;
            }
            else
            {
                if (aging_activity_anchor_ != anchor || aging_activity_ts_ == 0 || aging_activity_ts_ < anchor)
                {
                    aging_activity_anchor_ = anchor;
                    aging_activity_ts_ = anchor;
                    aging_activity_s_ = 0.0;
                }
                const double dt = static_cast<double>(view.ts - aging_activity_ts_) / static_cast<double>(units);
                aging_activity_s_ += dt * activity_rate_at(view.ts, units);
                aging_activity_ts_ = view.ts;
            }
        }
        if (budget_on)
        {
            if (!active)
            {
                budget_b_ = 0.0;
                budget_ts_ = 0;
                budget_anchor_ = 0;
            }
            else
            {
                if (budget_anchor_ != anchor || budget_ts_ == 0 || budget_ts_ < anchor)
                {
                    budget_anchor_ = anchor;
                    budget_ts_ = anchor;
                    budget_b_ = 0.0;
                }
                double rate = 1.0;
                if (config_.risk.aging_budget_clock == "activity")
                    rate = activity_rate_at(view.ts, units);
                else if (config_.risk.aging_budget_clock == "tick")
                {
                    const double ref_price = 0.5 * (view.top.bid_price + view.top.ask_price);
                    const double tick_bps = iteration::tick_bps_at(config_.quote.tick_size, ref_price);
                    const double d_actual = iteration::aging_effective_distance_bps(config_.quote.base_spread_bps, tick_bps,
                                                      config_.quote.explicit_venue_tick ? 1.0 : 2.0);
                    rate = iteration::aging_budget_tick_rate(config_.quote.base_spread_bps, d_actual,
                                                             config_.risk.aging_budget_tick_scale == "sqrt");
                }
                const double dt = static_cast<double>(view.ts - budget_ts_) / static_cast<double>(units);
                const double u = risk_limit() > 0
                                     ? std::clamp(std::abs(static_cast<double>(position_)) /
                                                      static_cast<double>(risk_limit()), 0.0, 1.0)
                                     : 0.0;
                budget_b_ += u * dt * rate;
                budget_ts_ = view.ts;
            }
        }
    }

    // The safe-side re-price one-shot request (the directional shield): the next quote build replaces both resting
    // sides, so the un-hit side leaves its stale price for the current fair instead of being held by the queue-hold rule.
    void request_full_refresh() { force_full_refresh_ = true; }

   private:

    // The signed depth imbalance the depth term reads: the raw configured-depth imbalance, or the wall gate's
    // age-weighted credible one when the gate is on. The wall gate swaps the source and nothing else. One place, so
    // the reference `fair_price` builds and the `fair_imb` field `--log-fair-ref` prints cannot disagree.
    double signal_depth_imbalance(const L2MarketView& view) const
    {
        return config_.signal.wall_gate_ms > 0
                   ? (config_.signal.wall_gate_norm_raw ? view.depth_imbalance_credible_raw
                                                        : view.depth_imbalance_credible)
                   : view.depth_imbalance;
    }

    // V2 Module 2: rolling natural tape notional for the DAS turnover term.  USD = units * price * ctVal / upc;
    // all public tape prints count (replay tape excludes our simulated fills; live must exclude own fills before
    // promotion).  Only armed DAS runs allocate anything.  Out-of-order prints are sorted so the window stays valid.
    void note_v2_trade(const MarketTrade& trade)
    {
        if (!config_.v2_das.armed() || !config_.v2_das.turnover_on()) return;
        const double upc = config_.quote.units_per_contract > 0.0 ? config_.quote.units_per_contract : 1.0;
        const double ct_val = (config_.quote.contract_size > 0.0 ? config_.quote.contract_size : 1.0) *
                              (config_.quote.multiplier > 0.0 ? config_.quote.multiplier : 1.0);
        const double usd = trade.price * static_cast<double>(trade.quantity) * ct_val / upc;
        if (!(usd >= 0.0) || !std::isfinite(usd)) return;
        const bool unordered = !v2_trades_.empty() && trade.ts < v2_trades_.back().first;
        v2_trades_.emplace_back(trade.ts, usd);
        v2_trade_sum_usd_ += usd;
        if (unordered) std::sort(v2_trades_.begin(), v2_trades_.end());
    }

    // H2 state reset (called when the L2 view is invalid or the top-of-book path replaces it): the trailing depth
    // window and the rate-limit anchor restart; the turnover tape deque is kept (it is a rolling tape window).
    void reset_v2_h2_state()
    {
        v2_depth_samples_.clear();
        v2_h2_state_ = v2_das::H2StateOutputs{};
        v2_h2_exp_ = v2_das::H2ExposureOutputs{};
        v2_h2_last_ts_ = 0;
        v2_h2_prev_lmax_usd_ = 0.0;
        v2_h2_lmax_hist_.clear();
        v2_h2_this_view_ = false;
    }

    // V2 Module 2: per-view depth (top k L1..Lk USD per side) + rolling natural turnover -> DAS outputs.  Depth is
    // read from the same L2 view the quote uses; the turnover window ends at the view's own clock (causal).  In H2
    // mode the raw depths also feed the trailing median window and the robust state; the exposure room and clips are
    // computed in update_iteration where position/working/ref are known (exposure_clips_h2).
    void note_v2_state(const L2MarketView& view)
    {
        v2_depth_valid_ = false;
        if (!config_.v2_das.armed())
        {
            v2_out_ = v2_das::Outputs{};
            return;
        }
        const double upc = config_.quote.units_per_contract > 0.0 ? config_.quote.units_per_contract : 1.0;
        const double ct_val = (config_.quote.contract_size > 0.0 ? config_.quote.contract_size : 1.0) *
                              (config_.quote.multiplier > 0.0 ? config_.quote.multiplier : 1.0);
        const std::size_t n = static_cast<std::size_t>(
            std::min<uint64_t>(std::max<uint64_t>(1, config_.v2_das.levels), L2MarketView::kSnapshotLevels));
        const auto side_usd = [&](const auto& levels, double top_px, uint64_t top_sz) -> double
        {
            double usd = 0.0;
            for (std::size_t i = 0; i < n; ++i)
            {
                const double p = levels[i].price;
                const double sz = levels[i].size;
                if (p > 0.0 && sz > 0.0) usd += p * sz * ct_val / upc;
            }
            if (usd <= 0.0 && top_px > 0.0 && top_sz > 0)
                usd = top_px * static_cast<double>(top_sz) * ct_val / upc;
            return usd;
        };
        double turn = 0.0;
        uint64_t prints = 0;
        if (config_.v2_das.turnover_on())
        {
            const uint64_t win_ms = config_.v2_das.turnover_window_s * 1000ULL;
            const uint64_t cutoff = view.ts > win_ms ? view.ts - win_ms : 0ULL;
            while (!v2_trades_.empty() && v2_trades_.front().first < cutoff)
            {
                v2_trade_sum_usd_ -= v2_trades_.front().second;
                v2_trades_.pop_front();
            }
            if (v2_trades_.empty()) v2_trade_sum_usd_ = 0.0;
            turn = std::max(0.0, v2_trade_sum_usd_);
            prints = static_cast<uint64_t>(v2_trades_.size());
        }
        const double d_bid_raw = side_usd(view.bid_levels, view.top.bid_price, view.top.bid_size);
        const double d_ask_raw = side_usd(view.ask_levels, view.top.ask_price, view.top.ask_size);
        v2_inputs_ = v2_das::Inputs{d_bid_raw, d_ask_raw, turn, prints};
        if (config_.v2_das.h2 && config_.v2_das.armed())
        {
            // H2: trailing median depth (window W_d seconds, >= N_min samples; else raw), then the pure state
            // arithmetic (dimensionless target/L_max, turnover support, rate-limited L_max).
            double d_bid_rob = d_bid_raw;
            double d_ask_rob = d_ask_raw;
            bool warm = false;
            if (config_.v2_das.depth_window_s > 0 && d_bid_raw > 0.0 && d_ask_raw > 0.0)
            {
                v2_depth_samples_.emplace_back(view.ts, d_bid_raw, d_ask_raw);
                const uint64_t win_ms = config_.v2_das.depth_window_s * 1000ULL;
                const uint64_t cutoff = view.ts > win_ms ? view.ts - win_ms : 0ULL;
                while (!v2_depth_samples_.empty() && std::get<0>(v2_depth_samples_.front()) < cutoff)
                    v2_depth_samples_.pop_front();
                if (v2_depth_samples_.size() >= config_.v2_das.depth_min_samples)
                {
                    std::vector<double> vb, va;
                    vb.reserve(v2_depth_samples_.size());
                    va.reserve(v2_depth_samples_.size());
                    for (const auto& smp : v2_depth_samples_)
                    {
                        vb.push_back(std::get<1>(smp));
                        va.push_back(std::get<2>(smp));
                    }
                    std::sort(vb.begin(), vb.end());
                    std::sort(va.begin(), va.end());
                    const auto med = [](const std::vector<double>& v) -> double
                    {
                        const std::size_t m = v.size();
                        return (m % 2 == 1) ? v[m / 2] : 0.5 * (v[m / 2 - 1] + v[m / 2]);
                    };
                    d_bid_rob = med(vb);
                    d_ask_rob = med(va);
                    warm = true;
                }
            }
            const double dt_s = (v2_h2_last_ts_ > 0 && view.ts > v2_h2_last_ts_)
                                    ? static_cast<double>(view.ts - v2_h2_last_ts_) / 1000.0
                                    : 0.0;
            v2_das::H2StateInputs hin{};
            hin.bid_depth_raw_usd = d_bid_raw;
            hin.ask_depth_raw_usd = d_ask_raw;
            hin.bid_depth_robust_usd = d_bid_rob;
            hin.ask_depth_robust_usd = d_ask_rob;
            hin.turnover_usd = turn;
            hin.prints = prints;
            hin.prev_lmax_usd = v2_h2_prev_lmax_usd_;
            hin.dt_s = dt_s;
            hin.depth_warm = warm;
            hin.exposure_ceiling_usd = config_.v2_das.exposure_ceiling_usd;
            hin.exposure_headroom_frac = config_.v2_das.exposure_headroom_frac;
            hin.ref_price = 0.5 * (view.top.bid_price + view.top.ask_price);
            hin.ct_val = ct_val;
            hin.upc = upc;
            hin.target_k = config_.v2_das.target_k;
            double roll60 = 0.0;
            for (const auto& kv : v2_h2_lmax_hist_)
                if (kv.first + 60000 >= view.ts && kv.second > roll60) roll60 = kv.second;
            hin.rolling_lmax_max60_usd = roll60;
            v2_h2_state_ = v2_das::evaluate_h2(config_.v2_das, hin);
            v2_h2_exp_ = v2_das::H2ExposureOutputs{};
            v2_h2_this_view_ = false;
            v2_depth_valid_ = v2_h2_state_.valid;
            if (v2_h2_state_.valid)
            {
                v2_h2_prev_lmax_usd_ = v2_h2_state_.lmax_usd;
                v2_h2_last_ts_ = view.ts;
                // H2c-2C history: the rate-limited L_max the next view sees, over the trailing 60 s.
                v2_h2_lmax_hist_.emplace_back(view.ts, v2_h2_state_.lmax_usd);
                while (!v2_h2_lmax_hist_.empty() && v2_h2_lmax_hist_.front().first + 60000 < view.ts)
                    v2_h2_lmax_hist_.pop_front();
            }
            // Mirror the H2 state into the legacy Outputs for shared bookkeeping/logging paths.
            v2_out_ = v2_das::Outputs{};
            v2_out_.valid = v2_h2_state_.valid;
            v2_out_.min_depth_usd = v2_h2_state_.min_depth_usd;
            v2_out_.total_depth_usd = v2_h2_state_.total_depth_usd;
            v2_out_.turnover_ratio = v2_h2_state_.turnover_ratio;
            v2_out_.multiplier = v2_h2_state_.multiplier;
            v2_out_.eff_bid_usd = v2_h2_state_.bid_depth_usd * v2_h2_state_.multiplier;
            v2_out_.eff_ask_usd = v2_h2_state_.ask_depth_usd * v2_h2_state_.multiplier;
            v2_out_.target_bid_usd = v2_h2_state_.target_bid_usd;
            v2_out_.target_ask_usd = v2_h2_state_.target_ask_usd;
            v2_out_.lmax_usd = v2_h2_state_.lmax_usd;
            v2_out_.turnover_floor = v2_h2_state_.turnover_floor;
            v2_out_.turnover_cap = v2_h2_state_.turnover_cap;
            v2_bound_mask_ = static_cast<uint32_t>(v2_h2_state_.rate_bound ? 2 : 0) |
                             static_cast<uint32_t>(v2_h2_state_.turnover_floor ? 16 : 0) |
                             static_cast<uint32_t>(v2_h2_state_.turnover_cap ? 32 : 0);
            return;
        }
        v2_out_ = v2_das::evaluate(config_.v2_das, v2_inputs_);
        v2_depth_valid_ = v2_out_.valid;
        v2_bound_mask_ = static_cast<uint32_t>(v2_out_.target_bid_cap ? 1 : 0) |
                         static_cast<uint32_t>(v2_out_.target_bid_floor ? 2 : 0) |
                         static_cast<uint32_t>(v2_out_.target_ask_cap ? 4 : 0) |
                         static_cast<uint32_t>(v2_out_.target_ask_floor ? 8 : 0) |
                         static_cast<uint32_t>(v2_out_.lmax_cap ? 16 : 0) |
                         static_cast<uint32_t>(v2_out_.lmax_floor ? 32 : 0) |
                         static_cast<uint32_t>(v2_out_.turnover_floor ? 64 : 0) |
                         static_cast<uint32_t>(v2_out_.turnover_cap ? 128 : 0);
    }

    // The mid, displaced by whichever signal this configuration selected. Each signal is a small
    // displacement of the same reference point, so the quoting logic below does not have to know
    // which one is active, and adding one no longer means editing the double-quote path.
    double fair_price(const L2MarketView& view) const
    {
        const double mid = (view.top.bid_price + view.top.ask_price) / 2.0;
        const double micro_price = view.micro_price > 0.0 ? view.micro_price : mid;
        const auto depth_shift = [&](double reference)
        {
            // The wall gate swaps the depth term's source, nothing else: the same shift, built on the age-weighted
            // imbalance. With the gate off the expression is the recorded one, character for character.
            const double imbalance = signal_depth_imbalance(view);
            // The displayed-imbalance hysteresis' no-step form (--obi-adverse-ticks=0): on a one-sided touch the
            // depth shift is suppressed rather than stepping the reference toward a thin book a sweep can walk
            // through. The widening form lives in `target_prices`, where the thin side is known per quote.
            if (config_.signal.obi_adverse_threshold > 0.0 && config_.signal.obi_adverse_ticks <= 0.0)
            {
                const double touch = static_cast<double>(view.top.bid_size) + static_cast<double>(view.top.ask_size);
                if (touch > 0.0 &&
                    std::abs(static_cast<double>(view.top.bid_size) - static_cast<double>(view.top.ask_size)) /
                            touch >=
                        config_.signal.obi_adverse_threshold)
                    return 0.0;
            }
            if (config_.signal.imbalance_shift_bps > 0.0 && reference > 0.0)
                return imbalance * config_.signal.imbalance_shift_bps / 1e4 * reference;
            return imbalance * config_.signal.imbalance_shift;
        };
        switch (config_.signal.signal_mode)
        {
            case L2SignalMode::Baseline:
                break;
            case L2SignalMode::Depth:
                return mid + depth_shift(mid);
            case L2SignalMode::Micro:
                return micro_price;
            case L2SignalMode::Flow:
                return micro_price + depth_shift(micro_price) +
                       trade_imbalance() * config_.signal.trade_imbalance_shift;
        }
        return mid;
    }

    // Position as a fraction of the quote skew's own normalization, clamped so a limit of zero cannot divide by it.
    // `skew_limit` is the decoupling: a risk cap of nineteen contracts can quote against a fifty-contract comfort
    // (the seat's own shape), which is the difference between shedding at two contracts and making a market.
    double position_ratio() const
    {
        // The skew's comfort: `skew_limit` when it is set (the decoupled cap/comfort form), else the cap. With the
        // default-off dynamic budget on, the comfort is the scaled C_eff (the same formula for every coin), while the
        // hard-cap gates read L_eff; both only tighten and both equal the configured values when the budget is off.
        const int64_t limit = eff_comfort_ > 0
                                  ? eff_comfort_
                                  : (config_.risk.skew_limit > 0 ? config_.risk.skew_limit : config_.risk.inventory_limit);
        if (limit <= 0) return 0.0;
        return std::clamp(static_cast<double>(position_) / static_cast<double>(limit), -1.0, 1.0);
    }

    // The cap the quote gates read: L_eff with the dynamic budget on, the configured inventory limit otherwise.
    int64_t risk_limit() const { return eff_limit_ > 0 ? eff_limit_ : config_.risk.inventory_limit; }

    // Whether the resting quotes must be pulled before new ones go out, and which of the two reasons
    // it was. This is the whole risk decision of the maker: a quote that is never refreshed is a free
    // option, and one that is refreshed on every tick pays the queue again every tick.
    bool needs_refresh(const TopOfBook& top, double fair_price)
    {
        if (force_full_refresh_)
        {
            force_full_refresh_ = false;
            cancel_pending_ = true;
            ++metrics_.price_refresh_count;
            return true;
        }
        const double market_mid = (top.bid_price + top.ask_price) / 2.0;
        const bool market_moved = last_market_mid_ <= 0.0 ||
                                  std::abs(market_mid - last_market_mid_) >= config_.quote.tick_size;
        if (market_moved) ++quote_age_;
        // The refresh threshold: a bps distance of the last quoted fair price when the run named one, else the
        // recorded tick count. `refresh_price_bps > 0` is the only branch that changes; with it absent the expression
        // is the recorded one, so every recorded run keeps its refresh decisions. The replay-only floor
        // (--refresh-floor-bps) applies under the tick ruler only: max(tick count * tick size, floor bps of the last
        // fair price). 0 leaves the recorded expression untouched.
        const double refresh_base =
            (config_.quote.refresh_price_bps > 0.0 && last_fair_price_ > 0.0
                 ? config_.quote.refresh_price_bps / 1e4 * last_fair_price_
                 : static_cast<double>(config_.quote.refresh_price_ticks) * config_.quote.tick_size);
        const double refresh_floor =
            (!(config_.quote.refresh_price_bps > 0.0) && config_.quote.refresh_floor_bps > 0.0 && last_fair_price_ > 0.0)
                ? config_.quote.refresh_floor_bps / 1e4 * last_fair_price_
                : 0.0;
        const bool price_changed =
            last_fair_price_ <= 0.0 || std::abs(fair_price - last_fair_price_) >= std::max(refresh_base, refresh_floor);
        // Holding a stale quote while the queue in front of it is being consumed is deliberate: that
        // consumption is the only mechanism that moves the order towards the front, so pulling the
        // quote to chase the price throws away the position it was accumulated for.
        if (quote_age_ >= config_.quote.max_quote_age && queue_activity_ > 0 && !price_changed &&
            queue_hold_count_ < config_.quote.max_queue_hold_count)
        {
            ++queue_hold_count_;
            quote_age_ = 0;
            queue_activity_ = 0;
            return false;
        }
        if (quote_age_ < config_.quote.max_quote_age && !price_changed) return false;
        if (price_changed)
        {
            ++metrics_.price_refresh_count;
            // When the fair price last moved, in the view clock the debounce reads.
            fair_change_ts_ = last_view_ts_;
        }
        else
            ++metrics_.age_refresh_count;
        cancel_pending_ = true;
        last_market_mid_ = market_mid;
        return true;
    }

    // ---------------------------------------------------------------------------------------------------------
    // P1-1a closing-side give and P1-1b cancel-in-flight adds (replay-only, default off).
    //
    // Both are one hysteresis pair over |position| in contracts: the latch arms when |position| reaches on contracts
    // and stays armed until |position| falls below off contracts (off 0 = the same as on, no hysteresis band). The
    // position's sign picks the sides: the closing side reduces |position| (long -> ask, short -> bid) and the adding
    // side increases it (long -> bid, short -> ask). A flat position or a sign flip releases the latch before the new
    // side is evaluated, so neither latch can carry a side across zero.
    // ---------------------------------------------------------------------------------------------------------

    // The P1-1a permitted price on the closing side: for a long (closing ask) at most `close_give_ticks` ticks behind
    // the closing-side touch, understood as the best ask rounded inward to the tick grid (the same clamp that keeps a
    // quote outside the touch); for a short (closing bid) at most `close_give_ticks` ticks behind the best bid.
    double close_give_bound(const TopOfBook& top, Side closing) const
    {
        const double tick = config_.quote.tick_size;
        const double slack = config_.risk.close_give_ticks * tick;
        if (closing == Side::Sell) return grid_ceil(top.ask_price) + slack;
        return grid_floor(top.bid_price) - slack;
    }

    bool close_quote_outside_give(const TopOfBook& top, Side closing) const
    {
        if (config_.quote.tick_size <= 0.0 || top.bid_price <= 0.0 || top.ask_price <= 0.0) return false;
        const double bound = close_give_bound(top, closing);
        const double eps = 1e-9 * std::max({1.0, std::abs(top.bid_price), std::abs(top.ask_price)});
        for (const auto& entry : open_orders_)
        {
            // Only the primary (clip 1) has to satisfy the give distance; extra layers keep their configured step
            // behind it, exactly as the other closing-side geometry flags define the primary target.
            if (entry.second.side != closing || entry.second.clip != 1) continue;
            if (closing == Side::Sell && entry.second.price > bound + eps) return true;
            if (closing == Side::Buy && entry.second.price < bound - eps) return true;
        }
        return false;
    }

    // The P1-1a latch. A transition pulls only the closing side when its resting primary quote is outside the give
    // distance (or, on release, so the Base geometry can be restored), and hands the placement to the open-orders
    // block below via `close_give_reprice_`. The adding side is never cancelled here: the closing side is repriced
    // alone while the adding side's resting quote stays working. When no working order exists the fresh quote build
    // already carries the new target, so no handoff is needed.
    void update_close_give_state(const TopOfBook& top)
    {
        if (config_.risk.close_give_ct_on == 0)
        {
            close_give_active_ = false;
            close_give_side_ = Side::Unknown;
            close_give_reprice_ = false;
            close_give_reprice_side_ = Side::Unknown;
            return;
        }
        // With no working orders the next quote build places both sides at the current targets, so any pending
        // reprice handoff has been satisfied.
        if (open_orders_.empty())
        {
            close_give_reprice_ = false;
            close_give_reprice_side_ = Side::Unknown;
        }
        const double upc = config_.quote.units_per_contract > 0.0 ? config_.quote.units_per_contract : 1.0;
        const auto to_units = [&](uint64_t contracts) -> int64_t
        {
            return static_cast<int64_t>(std::llround(static_cast<double>(contracts) * upc));
        };
        const int64_t on_units = to_units(config_.risk.close_give_ct_on);
        const int64_t off_units = to_units(config_.risk.close_give_ct_off > 0
                                               ? config_.risk.close_give_ct_off
                                               : config_.risk.close_give_ct_on);
        if (position_ == 0)
        {
            // A give quote still resting when the position becomes flat is pulled, so the flat book returns to the
            // Base two-sided quote rather than keeping a compressed side.
            if (close_give_active_ && close_give_side_ != Side::Unknown && has_working_order(close_give_side_))
            {
                request_cancel_side(close_give_side_);
                close_give_reprice_ = true;
                close_give_reprice_side_ = close_give_side_;
            }
            close_give_active_ = false;
            close_give_side_ = Side::Unknown;
            return;
        }
        const Side closing = position_ > 0 ? Side::Sell : Side::Buy;
        if (close_give_side_ != Side::Unknown && close_give_side_ != closing)
        {
            // The position flipped sign: the old closing side is now the adding side, so 1a releases without
            // cancelling it and the new closing side is evaluated below on its own threshold.
            close_give_active_ = false;
            close_give_side_ = Side::Unknown;
            close_give_reprice_ = false;
            close_give_reprice_side_ = Side::Unknown;
        }
        const int64_t abs_position = std::abs(position_);
        if (!close_give_active_ && abs_position >= on_units)
        {
            close_give_active_ = true;
            close_give_side_ = closing;
            ++close_give_events_;
            if (has_working_order(closing))
            {
                if (close_quote_outside_give(top, closing))
                {
                    request_cancel_side(closing);
                    close_give_reprice_ = true;
                    close_give_reprice_side_ = closing;
                }
            }
            else if (!open_orders_.empty())
            {
                // The adding side rests and the closing side has no quote: place the closing side alone at its give
                // target instead of waiting for the adding side's natural refresh.
                close_give_reprice_ = true;
                close_give_reprice_side_ = closing;
            }
        }
        else if (close_give_active_ && abs_position < off_units)
        {
            // Released: a resting closing quote at the give distance is pulled so the Base geometry is restored,
            // through the closing side alone.
            close_give_active_ = false;
            if (has_working_order(closing))
            {
                request_cancel_side(closing);
                close_give_reprice_ = true;
                close_give_reprice_side_ = closing;
            }
        }
        close_give_side_ = closing;
        if (close_give_active_) ++close_give_views_;
    }

    // The P1-1b latch. On arming (and on every active view, so a late order cannot rest) it pulls the adding side's
    // working orders -- L1, L2 and any in-flight order, all of which are in open_orders_ from the submit onward. The
    // one-request-per-order guard in cancel_requests() means a repeated active view asks for nothing new; only the
    // adding side is named, so the closing side is never cancelled by this latch.
    void update_cancel_adds_state()
    {
        if (config_.risk.cancel_adds_ct_on == 0)
        {
            cancel_adds_active_ = false;
            cancel_adds_side_ = Side::Unknown;
            return;
        }
        const double upc = config_.quote.units_per_contract > 0.0 ? config_.quote.units_per_contract : 1.0;
        const auto to_units = [&](uint64_t contracts) -> int64_t
        {
            return static_cast<int64_t>(std::llround(static_cast<double>(contracts) * upc));
        };
        const int64_t on_units = to_units(config_.risk.cancel_adds_ct_on);
        const int64_t off_units = to_units(config_.risk.cancel_adds_ct_off > 0
                                               ? config_.risk.cancel_adds_ct_off
                                               : config_.risk.cancel_adds_ct_on);
        if (position_ == 0)
        {
            cancel_adds_active_ = false;
            cancel_adds_side_ = Side::Unknown;
            return;
        }
        const Side adding = position_ > 0 ? Side::Buy : Side::Sell;
        if (cancel_adds_side_ != Side::Unknown && cancel_adds_side_ != adding)
        {
            cancel_adds_active_ = false;
            cancel_adds_side_ = Side::Unknown;
        }
        const int64_t abs_position = std::abs(position_);
        if (!cancel_adds_active_ && abs_position >= on_units)
        {
            cancel_adds_active_ = true;
            cancel_adds_side_ = adding;
            ++cancel_adds_events_;
        }
        else if (cancel_adds_active_ && abs_position < off_units)
        {
            cancel_adds_active_ = false;
            cancel_adds_side_ = Side::Unknown;
        }
        if (!cancel_adds_active_) return;
        ++cancel_adds_views_;
        if (has_working_order(adding))
        {
            // Count each order once over the latch's life: a later active view must not recount an order already
            // asked for, and the cancel path itself is bounded by cancel_requested_.
            for (const auto& entry : open_orders_)
            {
                if (entry.second.side == adding && cancel_requested_.count(entry.first) == 0)
                    ++cancel_adds_orders_;
            }
            request_cancel_side(adding);
        }
    }

    // The two prices a quote rests at, and the only copy of that arithmetic: the half width (a tick count or an
    // economic distance), the inventory skew, the weak-flow shift, the clamp outside the touch, the neutral quote at
    // the touch and the closing side. `quote()` used to compute the same block inline, because its gates mutate the
    // *quantities* between the prices and the placement; they still do and they still run there, but the prices no
    // longer have a second copy to drift from.
    //
    // The half width when the run asked for a basis-point distance: one tick is worth `tick_size / fair_price` of the
    // price, so a target of `D` basis points is `max(min_ticks, round(D / tick_bps))` ticks of the effective tick --
    // the same economic distance on every instrument and tick regime, which a fixed count is not. The recorded floor
    // is two ticks; a run with an explicit effective venue tick (`--venue-tick-size`) floors at one, so a bps target
    // worth one tick is honoured. `tick_size` here is the resolved effective tick: the book, the matcher, the
    // validators and the strategy all read the same `InstrumentSpec`.
    //
    // Grid snapping: the recorded arithmetic is `floor(price / tick) * tick` / `ceil(price / tick) * tick`, which in
    // binary can put a price that is already on the grid one tick out (0.0399 / 0.0001 = 398.99999999999994). The
    // explicit effective-venue-tick mode absorbs that 1e-9-tick quotient error; the recorded default keeps the old
    // arithmetic bit-for-bit, so every recorded run reproduces.
    double grid_floor(double price) const
    {
        const double tick = config_.quote.tick_size;
        if (!(tick > 0.0)) return price;
        const double q = price / tick;
        const double eps = config_.quote.explicit_venue_tick ? 1e-9 * std::max(1.0, std::abs(q)) : 0.0;
        return std::floor(q + eps) * tick;
    }
    double grid_ceil(double price) const
    {
        const double tick = config_.quote.tick_size;
        if (!(tick > 0.0)) return price;
        const double q = price / tick;
        const double eps = config_.quote.explicit_venue_tick ? 1e-9 * std::max(1.0, std::abs(q)) : 0.0;
        return std::ceil(q - eps) * tick;
    }
    struct QuoteTargets
    {
        double bid{0.0};
        double ask{0.0};
        bool valid{false};
    };

    QuoteTargets target_prices(const TopOfBook& top, double fair_price, double inventory_ratio,
                               double flow) const
    {
        if (fair_price <= 0.0) fair_price = (top.bid_price + top.ask_price) / 2.0;
        double half_width = config_.quote.base_spread;
        if (config_.policy.delta0_spread && policy_half_width_ > 0.0 && config_.quote.tick_size > 0.0)
        {
            // I1: the continuous delta0 rounded to the tick grid at the last step (the half-width is that tick count).
            half_width = policy_half_width_ * config_.quote.tick_size;
        }
        else if (config_.quote.base_spread_bps > 0.0 && config_.quote.tick_size > 0.0 && fair_price > 0.0)
        {
            const double tick_bps = config_.quote.tick_size / fair_price * 1e4;
            const double min_ticks = config_.quote.explicit_venue_tick ? 1.0 : 2.0;
            half_width = std::max(min_ticks, std::round(config_.quote.base_spread_bps / tick_bps)) *
                         config_.quote.tick_size;
        }
        // Owner P1 skew curve (default linear = the recorded arithmetic): the inventory shift reads f(u), not u, so
        // convex/stepped give less at low/mid inventory and the same at |u| = 1; the tier/neutral-band gates below
        // still read the raw inventory ratio.  u = q/C_eff and the half-width follows I3, so the curve is I3-aware.
        const double skew_ratio =
            iteration::skew_curve_value(inventory_ratio, config_.policy.skew_curve, config_.policy.skew_power,
                                        config_.policy.skew_knee_frac);
        // --linear-skew-off zeroes only the proportional term; `skew_ratio` is still computed for the A-S term below and
        // the comfort denominator is unchanged (L0 unless --skew-limit), so the two shifts are separable by one flag.
        const double inventory_shift = config_.risk.linear_skew_off ? 0.0 : skew_ratio * half_width;
        // The time-decaying half of the reservation price: Avellaneda-Stoikov's skew is `q*gamma*sigma^2*(T - t)`, and
        // folding the greeks into one bps figure leaves `inventory_ratio * as_skew_bps * remaining`. It is added to the
        // proportional shift above rather than replacing it, so a run that names neither knob behaves as every recorded row.
        // The tick-scaled ruler (--as-skew-ticks=N, replay-only): skew = N * tick_bps at this view's fair, in bps, so
        // the A-S shift is a fixed number of ticks across tick regimes; it replaces --as-skew-bps/the row skew while
        // named and then runs the same arithmetic and outward rounding below.
        const double as_skew_bps_eff =
            config_.risk.as_skew_ticks > 0.0 && fair_price > 0.0 && config_.quote.tick_size > 0.0
                ? config_.risk.as_skew_ticks * iteration::tick_bps_at(config_.quote.tick_size, fair_price)
                : config_.risk.as_skew_bps;
        double as_skew_shift = 0.0;
        if (as_skew_bps_eff > 0.0 && fair_price > 0.0)
        {
            // The clock: the session fraction (T - t) for the finite windows, the steady-state constant tau for a
            // 24/7 seat (owner 2026-12-10: UP/NES are continuous sessions; DNA/PI keep the session clock).
            const double clock = config_.risk.as_skew_steady ? 1.0 : session_remaining_fraction();
            // The dimensionless scaling: the fixed bps means "ordinary volatility, full inventory"; the local square
            // ratio, clamped to [0.5, 2.5], keeps one bps meaningful across instruments and volatility regimes. The
            // reference is either the recorded tick speed or the physical bps/s speed (a tick change does not move
            // the latter's ratio); `quoting::as_skew_vol_scale` owns the arithmetic and keeps the recorded expression
            // bit-for-bit when no bps reference is named.
            double scale = 1.0;
            if (config_.risk.as_skew_vol_scale_ref > 0.0 || config_.risk.as_skew_vol_scale_ref_bps > 0.0)
            {
                const double tick_bps = config_.quote.tick_size > 0.0 && fair_price > 0.0
                                            ? iteration::tick_bps_at(config_.quote.tick_size, fair_price)
                                            : 0.0;
                scale = iteration::as_skew_vol_scale(flow_volatility_ticks(), tick_bps,
                                                     config_.risk.as_skew_vol_scale_ref,
                                                     config_.risk.as_skew_vol_scale_ref_bps);
            }
            as_skew_shift = skew_ratio * (as_skew_bps_eff / 1e4) * fair_price * clock * scale;
        }
        double total_shift = inventory_shift + as_skew_shift;
        // The state-conditional inventory tier: a step of the center toward the side that would reduce the position,
        // only at or beyond the threshold. It adds no cancel of its own (it changes only the target this refresh
        // already computes), and a run naming neither flag keeps the recorded arithmetic.
        if (config_.signal.inventory_tier_frac > 0.0 && config_.signal.inventory_tier_bps > 0.0 &&
            fair_price > 0.0 && std::abs(inventory_ratio) >= config_.signal.inventory_tier_frac)
        {
            const double tier_shift = (config_.signal.inventory_tier_bps / 1e4) * fair_price;
            total_shift += inventory_ratio > 0.0 ? tier_shift : -tier_shift;
        }
        double weak_flow_spread_shift = 0.0;
        if (config_.signal.flow_guard && std::abs(flow) > config_.signal.weak_flow_threshold &&
            std::abs(inventory_ratio) > config_.quote.neutral_inventory_band)
            weak_flow_spread_shift = config_.signal.weak_flow_spread_shift_ticks * config_.quote.tick_size;
        double raw_bid = grid_floor(fair_price - half_width - total_shift - weak_flow_spread_shift);
        double raw_ask = grid_ceil(fair_price + half_width - total_shift + weak_flow_spread_shift);
        // The deep-band entry widening: while the position is at or beyond the band, the adding side's target moves
        // that many ticks further from the fair -- the next knife is caught at a better price without touching the
        // reducing side. Off at zero, so every recorded run keeps its geometry.
        if (config_.risk.entry_widen_ticks > 0.0 && config_.quote.tick_size > 0.0 && position_ != 0 &&
            risk_limit() > 0 &&
            static_cast<double>(std::abs(position_)) >=
                config_.risk.entry_widen_frac * static_cast<double>(risk_limit()))
        {
            const double widen = config_.risk.entry_widen_ticks * config_.quote.tick_size;
            if (position_ > 0)
                raw_bid -= widen;
            else
                raw_ask += widen;
        }
        // The large-tick no-dead-zone rule (owner 2026-12-10): with the A-S skew on, the closing side rounds towards
        // the trade when its target sits at least 0.3 of a tick into the move -- on UP's 5.56 bps tick a sub-tick skew
        // otherwise rounds away and the first adverse contracts are never worked. The touch clamps below keep both
        // sides passive.
        if (config_.risk.as_skew_inward_round && as_skew_bps_eff > 0.0 &&
            config_.quote.tick_size > 0.0 && position_ != 0)
        {
            const double inward_frac = 0.3;
            if (position_ > 0)
            {
                const double target = fair_price + half_width - total_shift;
                const double inside = grid_floor(target);
                if (target - inside >= inward_frac * config_.quote.tick_size) raw_ask = inside;
            }
            else
            {
                const double target = fair_price - half_width - total_shift;
                const double inside = grid_ceil(target);
                if (inside - target >= inward_frac * config_.quote.tick_size) raw_bid = inside;
            }
        }
        // The displayed-imbalance hysteresis: widen the thin side instead of stepping into it. A one-sided touch is the
        // book a sweep walks through; moving the thin side's target T ticks further from the mid is the "do not step
        // up" form. It changes only the target this refresh already computes, so it adds no cancel of its own.
        if (config_.signal.obi_adverse_threshold > 0.0 && config_.signal.obi_adverse_ticks > 0.0 &&
            config_.quote.tick_size > 0.0)
        {
            const double touch = static_cast<double>(top.bid_size) + static_cast<double>(top.ask_size);
            if (touch > 0.0)
            {
                const double imbalance =
                    (static_cast<double>(top.bid_size) - static_cast<double>(top.ask_size)) / touch;
                if (std::abs(imbalance) >= config_.signal.obi_adverse_threshold)
                {
                    const double widen = config_.signal.obi_adverse_ticks * config_.quote.tick_size;
                    if (imbalance > 0.0)
                        raw_ask += widen;  // the ask is the thin side
                    else
                        raw_bid -= widen;  // the bid is the thin side
                }
            }
        }
        const double passive_bid = grid_floor(top.bid_price);
        const double passive_ask = grid_ceil(top.ask_price);
        QuoteTargets targets{std::min(raw_bid, passive_bid), std::max(raw_ask, passive_ask), false};
        if (config_.quote.quote_at_best_when_neutral && std::abs(inventory_ratio) < 0.25 &&
            std::abs(flow) < config_.signal.toxicity_flow_threshold)
        {
            targets.bid = passive_bid;
            targets.ask = passive_ask;
        }
        if (config_.risk.close_side_ticks > 0.0 && config_.quote.tick_size > 0.0 && position_ != 0)
        {
            const double close_offset = config_.risk.close_side_ticks * config_.quote.tick_size;
            if (position_ > 0)
            {
                const double closing_ask = grid_ceil(fair_price + close_offset);
                targets.ask = std::max(passive_ask, std::min(targets.ask, closing_ask));
            }
            else
            {
                const double closing_bid = grid_floor(fair_price - close_offset);
                targets.bid = std::min(passive_bid, std::max(targets.bid, closing_bid));
            }
        }
        // The wind-down's price half: while it runs, the side that closes the position walks in towards the touch in
        // whole ticks as the clock advances -- up to `wind_down_skew_ticks` over the last minutes -- so the market meets
        // the reducing quote first. Whole ticks rather than a continuous distance because a price is on the grid: with a
        // one-tick budget on a three-tick quote the step lands at the halfway point, and a wider budget ramps in more
        // steps. The clamp keeps the quote outside the touch, and zero progress leaves the quote where it was.
        const double wind_down = wind_down_progress();
        if (wind_down > 0.0 && config_.risk.wind_down_skew_ticks > 0.0 && config_.quote.tick_size > 0.0 &&
            position_ != 0)
        {
            const auto moved = static_cast<uint64_t>(
                std::lround(wind_down * config_.risk.wind_down_skew_ticks));
            if (moved > 0)
            {
                const double step = static_cast<double>(moved) * config_.quote.tick_size;
                if (position_ > 0)
                    targets.ask = std::max(passive_ask, targets.ask - step);
                else
                    targets.bid = std::min(passive_bid, targets.bid + step);
            }
        }
        // The hold-timer: a position older than `max_hold_seconds` sheds itself, the closing side walking in by
        // `hold_skew_ticks` towards the touch. The same whole-tick walk as the wind-down, but keyed to the position's
        // age instead of the clock, so a stale tail is closed before its carry keeps compounding.
        const double hold_age = hold_age_seconds();
        // The state machine's quiet state: a jump inside the 30 s window turns the hold walk-in off -- the drift state
        // must not slow the exit. The hold itself is the recorded 1800 s / 1 tick cell, unchanged.
        const bool hold_enabled = !(config_.risk.state_routed_exit && drift_state_active());
        if (hold_enabled && hold_age >= config_.risk.max_hold_seconds && config_.risk.max_hold_seconds > 0.0 &&
            config_.risk.hold_skew_ticks > 0.0 && config_.quote.tick_size > 0.0 && position_ != 0)
        {
            const double step = config_.risk.hold_skew_ticks * config_.quote.tick_size;
            if (position_ > 0)
                targets.ask = std::max(passive_ask, targets.ask - step);
            else
                targets.bid = std::min(passive_bid, targets.bid + step);
        }
        // Inventory aging, T2 (--aging-walk-s): the closing side walks in by `hold_skew_ticks` once the position has
        // gone T2 seconds without a reduction -- the same whole-tick walk as the hold timer, keyed to the aging clock.
        const double aging_walk_age = aging_age_seconds();
        if (config_.risk.aging_walk_s > 0.0 && aging_walk_age >= config_.risk.aging_walk_s &&
            config_.risk.hold_skew_ticks > 0.0 && config_.quote.tick_size > 0.0 && position_ != 0)
        {
            const double step = config_.risk.hold_skew_ticks * config_.quote.tick_size;
            if (position_ > 0)
                targets.ask = std::max(passive_ask, targets.ask - step);
            else
                targets.bid = std::min(passive_bid, targets.bid + step);
        }
        // The exit-side floor: the reducing side may not be quoted closer to the fair than `close_floor_ticks` ticks
        // while the position is carried (and, with a positive frac, only once |q|/inventory_limit has reached it). It is
        // the last clamp, so it binds against the skew, the close-side walk-in, the wind-down and the hold timer alike:
        // the over-compression the P1 audit found is blocked, not re-tuned. It only widens the reducing side, so the
        // book stays outside the touch and bid < ask (the valid check below).
        if (config_.risk.close_floor_ticks > 0.0 && config_.quote.tick_size > 0.0 && position_ != 0)
        {
            const double limit = static_cast<double>(risk_limit());
            const bool gate = config_.risk.close_floor_frac <= 0.0 ||
                              (limit > 0.0 && static_cast<double>(std::abs(position_)) / limit >=
                                                 config_.risk.close_floor_frac);
            if (gate)
            {
                const double distance = config_.risk.close_floor_ticks * config_.quote.tick_size;
                if (position_ > 0)
                {
                    const double floor_ask = grid_ceil(fair_price + distance);
                    targets.ask = std::max(targets.ask, floor_ask);
                }
                else
                {
                    const double floor_bid = grid_floor(fair_price - distance);
                    targets.bid = std::min(targets.bid, floor_bid);
                }
            }
        }
        targets.valid = std::isfinite(targets.bid) && std::isfinite(targets.ask) && targets.bid < targets.ask;
        return targets;
    }

    // Move each side's primary quote **away** from the touch, in place, and never towards it.
    //
    // The asymmetry is the whole result, and it was measured the wrong way first: with every refresh amended, fills went
    // from 26 to 49 a window and the closed median from +9.83 to -5.92 bps, because the amended quote is always at the
    // fresh price and lands at the back of the level that price just cleared -- it is the mechanism that catches every
    // adverse print. The cancel path's short absence is a filter, and an amend removes it. Retreating is the case the
    // amend is for: one round trip, no gap at the level, and the quote is out of the way before the sweep arrives. An
    // advance keeps the cancel path, where the view it costs is a filter rather than a loss.
    //
    // A layer behind a primary is always left to the cancel path: it sits at a distance of its own, and moving it to the
    // primary's price would fold the ladder into one level. The local record takes the new price at once, because the
    // next view compares against it.
    void amend_resting_quotes(const TopOfBook& top, double fair_price)
    {
        const auto targets = target_prices(top, fair_price, position_ratio(), trade_imbalance());
        if (!targets.valid) return;
        // The B5 guard's at-risk side is being cancelled, not moved: an amend would leave it in the book and the cancel
        // path skips an order that was amended. Zero threshold leaves every recorded amend arm unchanged.
        const double guard_imbalance = config_.signal.obi_cancel_threshold > 0.0 ? touch_imbalance(top) : 0.0;
        const bool guard_skip_buy =
            config_.signal.obi_cancel_threshold > 0.0 && guard_imbalance <= -config_.signal.obi_cancel_threshold;
        const bool guard_skip_sell =
            config_.signal.obi_cancel_threshold > 0.0 && guard_imbalance >= config_.signal.obi_cancel_threshold;
        const double deadband = std::max(1.0, config_.quote.amend_deadband_ticks) * config_.quote.tick_size;
        for (auto& entry : open_orders_)
        {
            StrategyOrder& order = entry.second;
            const bool buy = order.side == Side::Buy;
            if ((buy && guard_skip_buy) || (!buy && guard_skip_sell)) continue;
            const double target = buy ? targets.bid : targets.ask;
            const double primary_price = buy ? last_placed_bid_ : last_placed_ask_;
            if (std::abs(order.price - primary_price) > 0.5 * config_.quote.tick_size) continue;
            if ((buy ? order.price - target : target - order.price) < deadband - 1e-12) continue;
            const auto total = order_totals_.find(entry.first);
            amend_requests_.push_back(AmendRequest{entry.first, target,
                                                   total != order_totals_.end() ? total->second
                                                                               : order.quantity});
            order.price = target;
            // The primary price the next refresh compares against is this one. Without this the second refresh in a row
            // cannot recognise the order it just moved -- `order.price` and `last_placed_*` disagree by the amend itself --
            // and the mechanism silently degrades to the cancels it replaced. Measured 2026-11-25 on UP 11-16: the
            // strategy's cancel count fell by 261 over 550 placements and the execution summary was identical to the
            // baseline, which is how a one-line omission reads as "the flag does nothing".
            if (buy)
                last_placed_bid_ = target;
            else
                last_placed_ask_ = target;
        }
    }

   public:
    // Phase 5a: the regime the session put the strategy in, with the schedule row's parameters. A zero parameter
    // keeps the base value; the row's mode is what gates the quoting.
    void set_regime(RegimeMode mode, uint64_t order_size, uint64_t inventory_limit, double spread_ticks,
                    double skew_bps) override
    {
        regime_ = mode;
        if (order_size > 0)
        {
            config_.quote.order_size = order_size;
        }
        if (inventory_limit > 0)
        {
            config_.risk.inventory_limit = static_cast<int64_t>(inventory_limit);
        }
        if (spread_ticks > 0.0 && config_.quote.tick_size > 0.0)
        {
            // The strategy's `base_spread` is a price distance; the schedule carries ticks, as the operator writes them
            // and as `--base-spread-ticks` does, and the factory's own conversion is `ticks x tick_size`.
            config_.quote.base_spread = spread_ticks * config_.quote.tick_size;
        }
        // The row's static skew and the CLI/profile's A-S time skew are different levers: a row that names a non-zero
        // skew overrides the run's value, a zero or an unspecified row keeps it. Assigning unconditionally is what made
        // `--as-skew-bps` inert: the session applies the ACTIVE regime with zeros and zeroed the flag on every session.
        if (skew_bps > 0.0) config_.risk.as_skew_bps = skew_bps;
    }

    RegimeMode regime() const { return regime_; }

    double as_skew_bps() const override { return config_.risk.as_skew_bps; }

    // The session's loss-latch hand-down: the reduce-only mode with its own clock (the moment it was armed and the
    // last reduction), so the timeout arm can tell how long the position has been stuck.
    void set_shadow_state(const ShadowState* shadow) override { shadow_ = shadow; }

    void set_kill_mode(KillMode mode) override
    {
        if (mode == KillMode::ReduceOnly && kill_mode_ != KillMode::ReduceOnly)
        {
            kill_ts_ = last_view_ts_;
            last_reduce_ts_ = 0;
        }
        kill_mode_ = mode;
    }

    // The market-view/quote state machine a fresh process starts with. The position, the average entry, the open and
    // submitted orders and the account are the account's, not the view's, and are deliberately left alone; the open
    // orders are cancelled through the normal pipeline path (the standby gate sets `cancel_pending_`).
    void reset_view_state() override
    {
        buy_intensity_ = 0.0;
        sell_intensity_ = 0.0;
        intensity_ts_ = 0;
        mid_1s_ago_ = 0.0;
        mid_1s_ts_ = 0;
        hawkes_pull_side_ = Side::Buy;
        hawkes_pull_active_ = false;
        hawkes_pull_until_ = 0;
        hawkes_was_above_sell_ = false;
        hawkes_was_above_buy_ = false;
        buy_volume_ = 0;
        sell_volume_ = 0;
        recent_trades_.clear();
        q_samples_bid_.clear();
        q_samples_ask_.clear();
        last_view_mid_ = 0.0;
        last_view_ts_ = 0;
        fair_change_ts_ = 0;
        high_price_above_ts_ = 0;
        high_price_short_cap_ready_ = false;
        quote_age_ = 0;
        queue_activity_ = 0;
        queue_hold_count_ = 0;
        last_fair_price_ = 0.0;
        last_market_mid_ = 0.0;
        last_placed_bid_ = 0.0;
        last_placed_ask_ = 0.0;
        ask_single_sided_ = false;
        bid_single_sided_ = false;
        cancel_side_pending_bid_ = false;
        cancel_side_pending_ask_ = false;
        // The P1-1 latches are view/day state: a fresh session begins with no active give, no pending 1b cancel and
        // no half-finished reprice, so a standby/close-out boundary cannot carry either latch into the next window.
        close_give_active_ = false;
        close_give_side_ = Side::Unknown;
        close_give_reprice_ = false;
        close_give_reprice_side_ = Side::Unknown;
        cancel_adds_active_ = false;
        cancel_adds_side_ = Side::Unknown;
        markout_estimate_ = MarkoutEstimate{};
    }

    double fair_price() const override { return last_fair_price_; }

    // The `[I1]` fair-reference fields of the last view (`--log-fair-ref`, log-only): the quote reference in price
    // units, its displacement off the mid in venue ticks, and the signed depth imbalance the depth term read.
    // Exposed so a unit test can pin the arithmetic the log prints without capturing stdout.
    [[nodiscard]] double iteration_fair_ref() const { return it_fair_ref_; }
    [[nodiscard]] double iteration_fair_shift_ticks() const { return it_fair_shift_ticks_; }
    [[nodiscard]] double iteration_fair_imbalance() const { return it_fair_imb_; }

    void sync_position(int64_t position) override
    {
        position_ = position;
        if (position_ == 0)
        {
            average_entry_ = 0.0;
            position_opened_ts_ = 0;
        }
    }

    // The public entry: the regime gate around the active quoting. Standby pulls every quote (the pipeline cancels the
    // resting ones and no new order leaves); the reduce-only and the wind-down keep only the side that closes the
    // carried position -- a flat position has nothing to reduce and quotes nothing.
    std::vector<StrategyOrder> quote(const std::string& symbol, const TopOfBook& top,
                                     double fair_price)
    {
        if (regime_ == RegimeMode::Standby)
        {
            cancel_pending_ = !open_orders_.empty();
            return {};
        }
        std::vector<StrategyOrder> orders = quote_active(symbol, top, fair_price);
        if (regime_ == RegimeMode::ReduceOnly || regime_ == RegimeMode::WindDown)
        {
            std::erase_if(orders, [this](const StrategyOrder& order)
                          {
                              return !((position_ > 0 && order.side == Side::Sell) ||
                                       (position_ < 0 && order.side == Side::Buy));
                          });
            if (orders.empty() && !open_orders_.empty())
            {
                cancel_pending_ = true;
            }
        }
        return orders;
    }

   private:
    // The active quoting: the full target computation the public `quote` gates by regime.
    std::vector<StrategyOrder> quote_active(const std::string& symbol, const TopOfBook& top,
                                            double fair_price)
    {
        std::vector<StrategyOrder> orders;
        if (top.bid_price <= 0.0 || top.ask_price <= 0.0 || top.bid_price >= top.ask_price ||
            (config_.quote.order_size == 0 && !(config_.policy.target_notional_usd > 0.0)) ||
            config_.quote.tick_size <= 0.0)
        {
            cancel_pending_ = !open_orders_.empty();
            return orders;
        }

        // I1/I2/I3 (default off): this view's policy values and log lines; sets L_eff/C_eff and whether the L5 guard
        // is silent.  Runs on every active view, before any early return, so the silent state and its cancels apply
        // even when the resting quotes are held.
        update_iteration(symbol, top, fair_price);
        if (config_.policy.l5_guard && l5_silent_)
        {
            if (position_ >= 0 && has_working_order(Side::Buy)) request_cancel_side(Side::Buy);
            if (position_ <= 0 && has_working_order(Side::Sell)) request_cancel_side(Side::Sell);
        }

        // B2 dwell state: updated on every active view before any early return, so the timer measures observed
        // continuous time above the threshold rather than only the views that reach the cap block.
        update_high_price_short_cap_state(fair_price > 0.0 ? fair_price : (top.bid_price + top.ask_price) / 2.0);

        // M3 state-conditional active exit (--state-taker-*, replay-only; frozen protocol §5): the market-only state
        // (rv15 >= rv_mult*sigma_ref OR the #4 retreat OR a 2-tick 5 s mid move), the latch (enter when |position|/L0 >=
        // u_safe and the state is active; reset on flat or state inactive), the adding-side silence + closing-side walk
        // while latched, and the reduce-only IOC taker slices once T seconds have passed latched.
        state_taker_state_active_ = false;
        if (config_.risk.state_taker_u_safe > 0.0 && last_view_ts_ > 0 && top.bid_price > 0.0 && top.ask_price > 0.0)
        {
            const double st_mid = (top.bid_price + top.ask_price) * 0.5;
            const uint64_t st_units = clock_units_per_second(last_view_ts_);
            state_taker_mid_hist_.emplace_back(last_view_ts_, st_mid);
            while (!state_taker_mid_hist_.empty() &&
                   last_view_ts_ - state_taker_mid_hist_.front().first > st_units * 10)
                state_taker_mid_hist_.pop_front();
            const double rv15 = shadow_ != nullptr ? shadow_->rv15_bps_min(symbol) : 0.0;
            const bool rv_hot = rv15 > 0.0 && rv15 >= config_.risk.state_taker_rv_mult * 27.5;
            const bool retreat = protective_retreat_active();
            bool jump_hot = false;
            if (config_.quote.tick_size > 0.0 && config_.risk.state_taker_move_window_s > 0.0)
            {
                const uint64_t win = static_cast<uint64_t>(std::llround(
                    config_.risk.state_taker_move_window_s * static_cast<double>(st_units)));
                if (win > 0 && last_view_ts_ > win)
                {
                    const uint64_t cutoff = last_view_ts_ - win;
                    for (auto it = state_taker_mid_hist_.rbegin(); it != state_taker_mid_hist_.rend(); ++it)
                    {
                        if (it->first <= cutoff)
                        {
                            jump_hot = std::abs(st_mid - it->second) / config_.quote.tick_size >=
                                       config_.risk.state_taker_move_ticks;
                            break;
                        }
                    }
                }
            }
            state_taker_state_active_ = rv_hot || retreat || jump_hot;
            const bool deep = position_ != 0 && risk_limit() > 0 &&
                              std::abs(static_cast<double>(position_)) >=
                                  config_.risk.state_taker_u_safe * static_cast<double>(risk_limit());
            if (kill_mode_ != KillMode::None)
            {
                state_taker_latched_ = false;
                state_taker_entry_ts_ = 0;
            }
            else
            {
                if (state_taker_latched_ && (position_ == 0 || !state_taker_state_active_))
                {
                    state_taker_latched_ = false;
                    state_taker_entry_ts_ = 0;
                }
                if (!state_taker_latched_ && deep && state_taker_state_active_)
                {
                    state_taker_latched_ = true;
                    state_taker_entry_ts_ = last_view_ts_;
                }
                if (state_taker_latched_)
                {
                    // Adding side silent: pull its resting quotes (the closing side is allowed to keep walking in).
                    if (position_ > 0 && has_working_order(Side::Buy)) request_cancel_side(Side::Buy);
                    if (position_ < 0 && has_working_order(Side::Sell)) request_cancel_side(Side::Sell);
                }
            }
            // Taker phase: latched, state still active, and T seconds since entry.
            if (state_taker_latched_ && state_taker_state_active_ && kill_mode_ == KillMode::None && position_ != 0 &&
                state_taker_entry_ts_ > 0 && last_view_ts_ > state_taker_entry_ts_ &&
                static_cast<double>(last_view_ts_ - state_taker_entry_ts_) >=
                    config_.risk.state_taker_t * static_cast<double>(st_units))
            {
                const bool closing_is_sell = position_ > 0;
                const Side closing = closing_is_sell ? Side::Sell : Side::Buy;
                int64_t pending = 0;
                for (const auto& entry : open_orders_)
                    if (entry.second.side == closing) pending += static_cast<int64_t>(entry.second.quantity);
                const int64_t room = std::abs(position_) - pending;
                if (room > 0 && !flatten_pending_)
                {
                    const double upc = config_.quote.units_per_contract > 0.0 ? config_.quote.units_per_contract : 1.0;
                    const double l0_ct = risk_limit() > 0 ? static_cast<double>(risk_limit()) / upc : 0.0;
                    const int64_t slice_ct = std::max<int64_t>(
                        1, static_cast<int64_t>(std::llround(config_.risk.state_taker_slice_frac * l0_ct)));
                    const uint64_t slice_units = static_cast<uint64_t>(slice_ct) * static_cast<uint64_t>(std::llround(upc));
                    const uint64_t quantity = std::min(static_cast<uint64_t>(room), slice_units);
                    if (quantity >= config_.quote.min_order_quantity)
                    {
                        const double step = config_.risk.state_taker_walk_ticks * config_.quote.tick_size;
                        double limit = closing_is_sell ? top.bid_price - step : top.ask_price + step;
                        if (limit <= 0.0) limit = config_.quote.tick_size;
                        StrategyOrder taker(closing, symbol, limit, quantity, 0, TimeInForce::Ioc);
                        taker.reduce_only = true;
                        orders.push_back(taker);
                        ++config_.counters.flatten_orders;
                        config_.counters.flatten_quantity += quantity;
                        last_fair_price_ = st_mid;
                        last_market_mid_ = st_mid;
                        quote_age_ = 0;
                        queue_activity_ = 0;
                        queue_hold_count_ = 0;
                        maybe_log_iteration(true);
                    }
                }
                if (has_working_order(closing)) request_cancel_side(closing);
                return orders;
            }
        }
        else if (config_.risk.state_taker_u_safe > 0.0)
        {
            state_taker_latched_ = false;
            state_taker_entry_ts_ = 0;
        }

        // The B5 imbalance guard's onset cancel (--obi-cancel-threshold): the thin side of a one-sided touch is the
        // at-risk side, and a resting order there must leave the book on the view the signal fires rather than wait
        // for the next refresh or be held by the queue-hold rule. This is the side-specific pull the directional
        // shield and the #4 retreats already use (`request_cancel_side`), so the safe side keeps its queue position
        // and a repeated view on the same signal does not ask twice (the one-request-per-order bound). It sits before
        // the flatten early return so every active view runs it; the quantity gate below withholds the side's new
        // quotes while the signal holds. Zero threshold skips the block, so every recorded run stands.
        if (config_.signal.obi_cancel_threshold > 0.0)
        {
            const double imbalance = touch_imbalance(top);
            if (imbalance >= config_.signal.obi_cancel_threshold && has_working_order(Side::Sell))
                request_cancel_side(Side::Sell);
            else if (imbalance <= -config_.signal.obi_cancel_threshold && has_working_order(Side::Buy))
                request_cancel_side(Side::Buy);
        }

        // Inventory discipline, before anything else: a position above the band is reduced rather than carried.
        // The order is a taker, not a quote: it is IOC (the unfilled remainder never rests) and reduce-only (the venue
        // caps it at the position instead of flipping it), so the run pays the spread and the taker fee for the risk it
        // is removing instead of keeping both. The in-process matcher fills it down the displayed ladder at the
        // instrument's taker fee (the conservative model); a venue fills it as a reduce-only market order. It is sent
        // even while quotes rest, because the position it is fixing is the one that already exists.
        // One flatten in flight at a time. Re-sending it on every view queued one order per view, and with the
        // configured order latency they all landed in one burst and each filled its own size against the ladder -- the
        // position overshot from -270 to +8,011 contracts on 2026-11-14 and the line's cell lost 378 USD in a day. A
        // live venue's reduceOnly cap would have stopped that, but the in-process matcher has no position to cap at, so
        // the strategy is what keeps one reduction order outstanding. While it is, the normal quote maintenance runs.
        // The deep-band bleed band: either the recorded flatten band, or the state machine's deep band (the frozen
        // 0.8 of the inventory limit) while the drift state is on and the taker leg is not ablated. The order shape and
        // the one-in-flight rule are the flatten path's own.
        int64_t bleed_band_units = 0;
        if (config_.risk.flatten_band_units > 0 && std::abs(position_) > config_.risk.flatten_band_units)
        {
            bleed_band_units = config_.risk.flatten_band_units;
        }
        else if (config_.risk.state_routed_exit && !config_.risk.state_routed_no_taker &&
                 risk_limit() > 0 && drift_state_active())
        {
            const int64_t band = static_cast<int64_t>(
                std::floor(config_.risk.exit_state_frac * static_cast<double>(risk_limit())));
            if (band > 0 && std::abs(position_) > band)
                bleed_band_units = band;
        }
        if (bleed_band_units > 0 && !flatten_pending_)
        {
            const int64_t excess = std::abs(position_) - bleed_band_units;
            const bool buy_to_reduce = position_ < 0;
            StrategyOrder flatten_order(buy_to_reduce ? Side::Buy : Side::Sell, symbol,
                                        buy_to_reduce ? top.ask_price : top.bid_price,
                                        static_cast<uint64_t>(excess), 0, TimeInForce::Ioc);
            flatten_order.reduce_only = true;
            orders.push_back(flatten_order);
            ++config_.counters.flatten_orders;
            config_.counters.flatten_quantity += static_cast<uint64_t>(excess);
            last_fair_price_ = (top.bid_price + top.ask_price) / 2.0;
            last_market_mid_ = last_fair_price_;
            quote_age_ = 0;
            queue_activity_ = 0;
            queue_hold_count_ = 0;
            maybe_log_iteration(true);
            return orders;
        }

        // Inventory aging, T3 (--aging-taker-s): once the position has gone T3 seconds without a reduction, the closing
        // side is worked by reduce-only IOC taker slices at the touch (at most --aging-taker-slice-ct contracts,
        // 0 = the whole room). Resting closing quotes are pulled, the adding side is silent, and one slice is in flight
        // at a time (`flatten_pending_`); the in-process matcher fills it at the venue's taker fee.
        if (config_.risk.aging_taker_s > 0.0 && position_ != 0 && kill_mode_ == KillMode::None &&
            (aging_taker_active_ || aging_age_seconds() >= config_.risk.aging_taker_s))
        {
            aging_taker_active_ = true;
            const bool closing_is_sell = position_ > 0;
            const Side closing = closing_is_sell ? Side::Sell : Side::Buy;
            int64_t pending = 0;
            for (const auto& entry : open_orders_)
                if (entry.second.side == closing) pending += static_cast<int64_t>(entry.second.quantity);
            const int64_t room = std::abs(position_) - pending;
            if (!flatten_pending_ && room > 0)
            {
                const double upc = config_.quote.units_per_contract > 0.0 ? config_.quote.units_per_contract : 1.0;
                uint64_t quantity = static_cast<uint64_t>(room);
                if (config_.risk.aging_taker_slice_ct > 0)
                {
                    const uint64_t slice = static_cast<uint64_t>(config_.risk.aging_taker_slice_ct) *
                                           static_cast<uint64_t>(std::llround(upc));
                    if (slice > 0) quantity = std::min(quantity, slice);
                }
                if (quantity >= config_.quote.min_order_quantity)
                {
                    const double touch = closing_is_sell ? top.bid_price : top.ask_price;
                    if (touch > 0.0)
                    {
                        StrategyOrder taker(closing, symbol, touch, quantity, 0, TimeInForce::Ioc);
                        taker.reduce_only = true;
                        orders.push_back(taker);
                        ++config_.counters.flatten_orders;
                        config_.counters.flatten_quantity += quantity;
                        last_fair_price_ = (top.bid_price + top.ask_price) / 2.0;
                        last_market_mid_ = last_fair_price_;
                        quote_age_ = 0;
                        queue_activity_ = 0;
                        queue_hold_count_ = 0;
                        maybe_log_iteration(true);
                    }
                }
            }
            // From T3 the taker slices are the closing side's only worker: pull any resting closing quote.
            if (has_working_order(closing)) request_cancel_side(closing);
            return orders;
        }

        // The P1-1 latches are evaluated on every active view that reaches the quoting path, before the refresh
        // handoff: 1b's cancels must be armed before any new quote can rest, and 1a's transition decides whether the
        // closing side alone needs a reprice. Both are no-ops when their flags are off.
        update_close_give_state(top);
        update_cancel_adds_state();

        bool close_give_placement = false;
        if (!open_orders_.empty())
        {
            // needs_refresh records the reason and arms the cancel; the new quotes go out on the next
            // view, once the cancels have been acknowledged. With amend on, the primary of each side whose price simply
            // moved is moved in place instead, and the cancel list leaves those orders alone.
            const bool refresh = needs_refresh(top, fair_price) ||
                                 (config_.risk.reduce_only_exit && wind_down_progress() > 0.0);
            if (refresh)
            {
                // A full refresh re-places both sides at their current targets, so any pending side-only handoff
                // is satisfied by it.
                close_give_reprice_ = false;
                close_give_reprice_side_ = Side::Unknown;
                // The state switch, when the run asked for it: amend only while the book is toxic, and keep the cancel
                // path while it is calm. The two branches are counted so an arm can say which one it actually ran.
                const bool amend_now = config_.quote.amend_instead_of_cancel ||
                                       (config_.quote.amend_on_toxicity && toxicity_state());
                if (config_.quote.amend_on_toxicity)
                {
                    if (amend_now)
                        ++config_.counters.toxicity_amends;
                    else
                        ++config_.counters.toxicity_refreshes;
                }
                if (amend_now) amend_resting_quotes(top, fair_price);
                return orders;
            }
            // P1-1a side-only reprice handoff: the give latch changed only the closing side. Wait for that side's
            // cancel to be acknowledged (so a second order never doubles the side), then fall through to the quote
            // build and emit only the side(s) that hold no working order; the adding side keeps its resting quote.
            if (config_.risk.close_give_ct_on > 0 && close_give_reprice_)
            {
                if (close_give_reprice_side_ != Side::Unknown && has_working_order(close_give_reprice_side_))
                    return orders;
                close_give_placement = true;
            }
            else
            {
                return orders;
            }
        }
        // The reduce-only exit: once the wind-down clock has started, the only order is the closing side at the touch,
        // for what is carried and never more. The price makes it a taker and the size makes it reduce-only, so the
        // position is flattened rather than crossed and never flipped; `--close-out` stays the fallback for whatever a
        // partial fill leaves. A run that does not name it keeps the passive wind-down every recorded row ran.
        if (config_.risk.reduce_only_exit && wind_down_progress() > 0.0)
        {
            const uint64_t carried = static_cast<uint64_t>(position_ < 0 ? -position_ : position_);
            const uint64_t quantity = std::min(carried, config_.quote.order_size);
            // Both flags are set on the exit itself: the size makes it reduce-only and the touch makes it a taker, and
            // without `reduce_only` a run whose quotes are post-only had the global override mark this order post-only
            // too -- a post-only IOC never fills, so the wind-down clock would have flattened nothing (audit
            // 2026-12-24; inert today because no profile configures a wind-down clock with reduce_only_exit).
            if (position_ > 0 && quantity > 0)
            {
                orders.emplace_back(Side::Sell, symbol, top.bid_price, quantity, 0);
                orders.back().reduce_only = true;
                orders.back().post_only = false;
                last_placed_ask_ = top.bid_price;
            }
            else if (position_ < 0 && quantity > 0)
            {
                orders.emplace_back(Side::Buy, symbol, top.ask_price, quantity, 0);
                orders.back().reduce_only = true;
                orders.back().post_only = false;
                last_placed_bid_ = top.ask_price;
            }
            if (!orders.empty())
            {
                last_fair_price_ = fair_price;
                last_market_mid_ = (top.bid_price + top.ask_price) / 2.0;
                quote_age_ = 0;
                queue_activity_ = 0;
                queue_hold_count_ = 0;
                ++config_.counters.reduce_only_exit_orders;
                maybe_log_iteration(true);
            }
            return orders;
        }
        if (fair_price <= 0.0) fair_price = (top.bid_price + top.ask_price) / 2.0;

        const double inventory_ratio = position_ratio();
        // The base quantity is the view's clip: the target-notional size when I1 names one, else the configured order
        // size.  I3 never scales the clip (only the cap and the skew comfort); a clip above a tightened L_eff is
        // capped at L_eff in update_iteration.
        const uint64_t base_size = eff_clip_ > 0 ? eff_clip_ : config_.quote.order_size;
        // In a size mode (target-notional, or the P1 merged rule) the per-side clip is authoritative, including a
        // zero clip (a side the share cap or the room lock suppressed must stay silent); the off path keeps base_size.
        uint64_t buy_quantity = size_mode_active_ ? eff_clip_buy_ : base_size;
        uint64_t sell_quantity = size_mode_active_ ? eff_clip_sell_ : base_size;
        if (position_ >= risk_limit()) buy_quantity = 0;
        if (position_ <= -risk_limit()) sell_quantity = 0;
        // The B5 imbalance guard's quote gate (--obi-cancel-threshold): a bid-heavy touch is an ask a buyer would
        // lift, an ask-heavy touch is a bid a seller would hit, so the at-risk side is not quoted at all while the
        // top-1 imbalance is at or above X. The whole side goes quiet, adding and reducing quotes alike: B5 removes
        // the at-risk side's fills regardless of whether the quote would open or close the position. No hysteresis
        // and no cooldown; after the signal clears the side is eligible again and returns at its next normal refresh.
        // It can only zero, and no later gate re-opens a zero quantity. Zero threshold skips the block.
        if (config_.signal.obi_cancel_threshold > 0.0)
        {
            const double imbalance = touch_imbalance(top);
            if (imbalance >= config_.signal.obi_cancel_threshold)
                sell_quantity = 0;
            else if (imbalance <= -config_.signal.obi_cancel_threshold)
                buy_quantity = 0;
        }
        // The one-sided retreat: from a fraction of the cap the adding side stops opening, so the inventory is worked
        // down by the closing side alone instead of being carried into the mark. The hard cap above is this rule at
        // 1.0 and the fraction acts earlier; it is off at zero, which is what every recorded run asks for.
        if (config_.risk.onesided_inventory_frac > 0.0 && risk_limit() > 0)
        {
            const double opening_at =
                config_.risk.onesided_inventory_frac * static_cast<double>(risk_limit());
            if (static_cast<double>(position_) >= opening_at)
                buy_quantity = 0;
            else if (static_cast<double>(position_) <= -opening_at)
                sell_quantity = 0;
        }
        // Inventory aging, T1 (--aging-add-stop-s): after T1 seconds without a reduction the adding side goes silent,
        // the closing side keeps working. Zero leaves the recorded quotes unchanged.  The A1 v3.1 soft-age substitute
        // (--aging-add-stop-mode=soft) replaces this silence with the age-gated taper below (adding side stays quoted,
        // closing side unchanged); hard is the existing silence exactly.
        // NES native Phase 0: the add-stop threshold is the static aging_add_stop_s, or the distance-scaled window /
        // diffusion clock when named; --aging-add-stop-min-adverse-bps=B>0 turns the stop (hard or soft) into the
        // conjunction age >= threshold AND -open_pnl_bps() >= B. With all new flags absent this is the recorded rule.
        const bool aging_soft = config_.risk.aging_add_stop_mode == "soft";
        const double aging_stop_s = aging_add_stop_threshold_seconds(symbol, top);
        const bool aging_stop_active = aging_stop_s > 0.0 && aging_age_seconds() >= aging_stop_s &&
                                       (config_.risk.aging_add_stop_min_adverse_bps <= 0.0 ||
                                        -open_pnl_bps() >= config_.risk.aging_add_stop_min_adverse_bps);
        if (!aging_soft && aging_stop_active)
        {
            if (position_ > 0)
                buy_quantity = 0;
            else if (position_ < 0)
                sell_quantity = 0;
        }
        // NES native Phase 0 ∫u dt budget, hard seal: once b >= B_u the adding side is silent until the anchor resets
        // (a reduction or flat); the closing side keeps working. The b < B_u soft taper is applied after clip taper.
        const bool budget_on = config_.risk.aging_budget_u_s > 0.0;
        if (budget_on && position_ != 0 && budget_b_ >= config_.risk.aging_budget_u_s)
        {
            if (position_ > 0)
                buy_quantity = 0;
            else if (position_ < 0)
                sell_quantity = 0;
        }
        // M3 (--state-taker-*): while the state latch is on, the adding side is silent; the closing side keeps working
        // (walking in by `state_taker_passive_ticks`) and becomes the taker phase after T seconds latched.
        if (state_taker_latched_ && position_ != 0)
        {
            if (position_ > 0) buy_quantity = 0;
            else if (position_ < 0) sell_quantity = 0;
        }
        // P1-1b (--cancel-adds-ct-on/off, replay-only): while the adding-side cancel latch is active the adding side
        // places nothing; its working orders were cancelled on the transition and the latch keeps requesting the pull
        // so a late order cannot rest. The closing side keeps its full size and is never cancelled by this rule.
        if (cancel_adds_active_ && position_ != 0)
        {
            if (position_ > 0) buy_quantity = 0;
            else if (position_ < 0) sell_quantity = 0;
        }
        // The high-price short-inventory cap (--high-price-short-cap=price:frac): in the high-probability tail the
        // short side is the expensive side of the terminal jump, so while the reference price is strictly above the
        // threshold the sell side is capped so that it cannot take the position below `-frac * inventory_limit`.
        // The room is clipped out of the sell quantity (or the side is suppressed when the room is empty or below the
        // venue minimum); the buy side and the long-reducing sells keep their size. This is a quote rule, not a
        // post-hoc fill clip: the engine re-quotes and re-fills under it. Zero on either field leaves every recorded
        // run unchanged. With --high-price-short-cap-dwell-ms=N (B2) the cap is also gated on the dwell state, so a
        // brief excursion above the threshold does not arm it.
        if (config_.risk.high_price_short_cap_frac > 0.0 && config_.risk.high_price_short_cap_price > 0.0 &&
            risk_limit() > 0 && fair_price > config_.risk.high_price_short_cap_price &&
            (config_.risk.high_price_short_cap_dwell_ms == 0 || high_price_short_cap_ready_))
        {
            const int64_t short_cap = static_cast<int64_t>(
                config_.risk.high_price_short_cap_frac * static_cast<double>(risk_limit()));
            const int64_t room = short_cap + position_;
            if (room <= 0)
            {
                sell_quantity = 0;
            }
            else if (static_cast<uint64_t>(room) < sell_quantity)
            {
                sell_quantity = static_cast<uint64_t>(room) < config_.quote.min_order_quantity
                                    ? uint64_t{0}
                                    : static_cast<uint64_t>(room);
            }
        }
        // The size throttle: while the carried position is marked against us by at least `throttle_adverse_bps`, the
        // side that would ADD to it quotes `throttle_units` -- zero pauses that side entirely -- and the closing side
        // keeps its full size. It is the non-price answer to the question the wind-down's skew was refused for: remove
        // adverse flow without walking the exit into the book. Off at zero, so every recorded run stands.
        if (config_.risk.throttle_adverse_bps > 0.0 && position_ != 0 &&
            -open_pnl_bps() >= config_.risk.throttle_adverse_bps)
        {
            if (position_ > 0)
                buy_quantity = std::min(buy_quantity, config_.risk.throttle_units);
            else
                sell_quantity = std::min(sell_quantity, config_.risk.throttle_units);
            ++config_.counters.throttled_quotes;
        }
        // The wind-down, before the other quantity rules so nothing further down can re-open the side it closes: in the
        // last minutes before the named end the position is worked by the closing side alone. Zero progress -- the
        // default -- leaves both sides exactly as they were.
        const double wind_down = wind_down_progress();
        if (wind_down > 0.0)
        {
            ++config_.counters.wind_down_views;
            if (position_ > 0)
                buy_quantity = 0;
            else if (position_ < 0)
                sell_quantity = 0;
        }
        if (config_.signal.flow_guard)
        {
            const double flow = trade_imbalance();
            if (flow > config_.signal.toxicity_flow_threshold) sell_quantity = 0;
            if (flow < -config_.signal.toxicity_flow_threshold) buy_quantity = 0;
            if (std::abs(flow) > config_.signal.weak_flow_threshold &&
                std::abs(inventory_ratio) > config_.quote.neutral_inventory_band)
            {
                const double weak_scale = std::max(0.0, config_.signal.weak_flow_quote_scale);
                buy_quantity = static_cast<uint64_t>(std::max(
                    0.0, static_cast<double>(buy_quantity) * weak_scale));
                sell_quantity = static_cast<uint64_t>(std::max(
                    0.0, static_cast<double>(sell_quantity) * weak_scale));
            }
        }
        // The single-sided flow bias, with a hysteresis band: once the trade imbalance reaches `single_sided_enter`
        // one-sided, the against-flow side is paused, and it stays paused until the flow relaxes below
        // `single_sided_exit`. The band is what the depth-imbalance prototype lacked: a flow that hovers at the
        // threshold re-quotes the side into churn, and the separation of the two thresholds stops that. Off when
        // `single_sided_enter` is zero, so every recorded run stands.
        if (config_.signal.single_sided_enter > 0.0)
        {
            const double flow = trade_imbalance();
            const double exit = config_.signal.single_sided_exit > 0.0
                                    ? config_.signal.single_sided_exit
                                    : config_.signal.single_sided_enter;
            if (flow > config_.signal.single_sided_enter) ask_single_sided_ = true;
            else if (flow < exit) ask_single_sided_ = false;
            if (flow < -config_.signal.single_sided_enter) bid_single_sided_ = true;
            else if (flow > -exit) bid_single_sided_ = false;
            if (ask_single_sided_) sell_quantity = 0;
            if (bid_single_sided_) buy_quantity = 0;
        }
        // The Hawkes same-side flow nowcast's arm: the taker flow's decay-weighted intensity share. The side the flow
        // is hitting is pulled while its share is above `hawkes_ratio`; both 0 leave every recorded run unchanged.
        if (config_.signal.hawkes_ratio > 0.0 && config_.signal.hawkes_hold_ms == 0)
        {
            const double total = buy_intensity_ + sell_intensity_;
            // The registered condition: with `hawkes_move_bps` > 0 the pull fires only when the mid has already moved
            // that far in the last second -- the informed part of a high-flow state, not the quiet accumulation.
            bool armed = true;
            if (config_.signal.hawkes_move_bps > 0.0)
            {
                armed = false;
                if (mid_1s_ago_ > 0.0 && last_view_mid_ > 0.0)
                    armed = std::abs(last_view_mid_ - mid_1s_ago_) / last_view_mid_ * 1e4 >=
                            config_.signal.hawkes_move_bps;
            }
            if (total > 0.0 && armed)
            {
                const double buy_share = buy_intensity_ / total;
                if (buy_share > config_.signal.hawkes_ratio) sell_quantity = 0;
                else if (buy_share < 1.0 - config_.signal.hawkes_ratio) buy_quantity = 0;
            }
        }
        // The deep-band exit-size rule: while the carried position is at or beyond the band and the episode's adverse
        // displacement is still under the drift boundary -- and neither #4 retreat is on -- the reducing side quotes a
        // fraction of its size, so the bounce inventory is kept instead of being sold into a not-yet-trending mark. It
        // is the last size rule; the minimum-size clamp below still applies. Zero leaves every recorded run unchanged.
        if (config_.risk.exit_size_frac > 0.0 && config_.risk.exit_size_frac < 1.0 && position_ != 0 &&
            risk_limit() > 0)
        {
            if (static_cast<double>(std::abs(position_)) >=
                    config_.risk.exit_state_frac * static_cast<double>(risk_limit()) &&
                episode_adverse_ticks() < config_.risk.exit_state_ticks && !protective_retreat_active())
            {
                auto& quantity = position_ > 0 ? sell_quantity : buy_quantity;
                quantity = static_cast<uint64_t>(static_cast<double>(quantity) * config_.risk.exit_size_frac);
            }
        }
        // The state machine's drift state: the adding side stops opening for the frozen 30 s window -- the recorded
        // one-sided stop's conditional form (the unconditional arm failed on the quiet-day captures; this one only
        // fires after a jump). The reducing side keeps its full size.
        if (config_.risk.state_routed_exit && drift_state_active() && position_ != 0)
        {
            if (position_ > 0)
                buy_quantity = 0;
            else
                sell_quantity = 0;
        }
        // I2 (default off): while the L5 guard is silent the quote is reduce-only: the side that would add to the
        // carried position is not quoted (both sides when flat, which is the intended auto-silent dark state); the
        // reducing side keeps quoting.  The add-side cancels were already requested above, before the hold branch.
        if (config_.policy.l5_guard && l5_silent_)
        {
            if (position_ >= 0) buy_quantity = 0;
            if (position_ <= 0) sell_quantity = 0;
        }
        // A scaled-down quote still has to be a size the venue accepts. Zero stays zero: that side is
        // deliberately paused, not shrunk.
        const auto at_least_minimum = [this](uint64_t quantity)
        {
            return quantity == 0 ? uint64_t{0} : std::max(quantity, config_.quote.min_order_quantity);
        };
        buy_quantity = at_least_minimum(buy_quantity);
        sell_quantity = at_least_minimum(sell_quantity);
        // M2a continuous clip taper (--clip-taper-p=P, replay-only): the adding side's clip x (1-u)^p, u=|position|/L0; the
        // closing side stays 100%; room/share calculations are unchanged and the result respects the min lot. u=0 (flat)
        // leaves both sides unchanged; a tapered quantity below the minimum is raised to the minimum (never above base).
        // A1 v3.1 soft-age substitute (--aging-add-stop-mode=soft): the same taper is applied only once age >= S, with
        // m = clamp((1-u)^P, m_floor, 1) and m = 1 at age < S; the adding side is not silenced and the closing side stays
        // full. u = |position|/risk_limit() is the normalized |q|*P*ctVal/(K*N0) under --usd-cap-k; the min-lot clamp is
        // m_floor = min_order_quantity/base_clip. Hard (default) keeps the continuous M2a taper exactly as before.
        if (config_.risk.clip_taper_p > 0.0 && position_ != 0 && risk_limit() > 0)
        {
            const bool taper_active = !aging_soft || aging_stop_active;
            if (taper_active)
            {
                const double u = std::min(1.0, std::abs(static_cast<double>(position_)) /
                                                   static_cast<double>(risk_limit()));
                // The clip is quoted in whole contracts: floor the tapered quantity to the contract grid
                // (units_per_contract), never below the venue minimum and never above Base. (tests use upc = 1, so
                // the grid is 1 unit there.)
                const double upc = config_.quote.units_per_contract > 0.0 ? config_.quote.units_per_contract : 1.0;
                if (position_ > 0)
                    buy_quantity = iteration::clip_taper_quantity(buy_quantity, u, config_.risk.clip_taper_p, upc,
                                                                  config_.quote.min_order_quantity);
                else
                    sell_quantity = iteration::clip_taper_quantity(sell_quantity, u, config_.risk.clip_taper_p, upc,
                                                                   config_.quote.min_order_quantity);
            }
        }
        // NES native Phase 0 ∫u dt budget, soft-in half (b < B_u): the adding side's clip is multiplied by
        // m = max(m_min, 1 - (b/B_u)^p); m_min = min(1, taper_min_contracts/base_clip) is the contract floor; the
        // closing side stays 100%; the hard seal (b >= B_u) was applied in the add-stop block above. b is the integral
        // of u = |position|/risk_limit() over the selected clock since the last reduction/open (wall/tick/activity).
        if (budget_on && position_ != 0 && risk_limit() > 0 && budget_b_ < config_.risk.aging_budget_u_s)
        {
            const double upc = config_.quote.units_per_contract > 0.0 ? config_.quote.units_per_contract : 1.0;
            if (position_ > 0)
                buy_quantity = iteration::aging_budget_quantity(buy_quantity, budget_b_,
                                                                config_.risk.aging_budget_u_s,
                                                                config_.risk.aging_budget_taper_p,
                                                                config_.risk.aging_budget_taper_min, upc,
                                                                config_.quote.min_order_quantity);
            else
                sell_quantity = iteration::aging_budget_quantity(sell_quantity, budget_b_,
                                                                 config_.risk.aging_budget_u_s,
                                                                 config_.risk.aging_budget_taper_p,
                                                                 config_.risk.aging_budget_taper_min, upc,
                                                                 config_.quote.min_order_quantity);
        }
        // The prices come from the one function that computes them, and every gate below reads them without moving
        // them: the closing side, the clamp outside the touch and the neutral quote are inside `target_prices`.
        const auto targets = target_prices(top, fair_price, inventory_ratio, trade_imbalance());
        if (!targets.valid) return orders;
        double bid_price = targets.bid;
        double ask_price = targets.ask;
        // M3 latch: the closing side tightens by walking in `state_taker_passive_ticks` ticks (whole ticks, outside the
        // touch), the same geometry as the hold timer's walk; the adding side is silent via the quantity block above.
        if (state_taker_latched_ && position_ != 0 && config_.risk.state_taker_passive_ticks > 0.0 &&
            config_.quote.tick_size > 0.0)
        {
            const double step = config_.risk.state_taker_passive_ticks * config_.quote.tick_size;
            if (position_ > 0)
                ask_price = std::max(grid_ceil(top.ask_price), ask_price - step);
            else
                bid_price = std::min(grid_floor(top.bid_price), bid_price + step);
        }

        // P1-1a closing-side give (--close-give-ct-on/off/ticks, replay-only): while the hysteresis latch is active the
        // closing side's primary quote is clamped to at most `close-give-ticks` ticks behind its own touch. Touch =
        // the best price on the side that reduces |position| (long -> best ask, short -> best bid), rounded inward to
        // the tick grid exactly as target_prices' passive clamp does; distance = (ask - touch_ask)/tick for a long and
        // (touch_bid - bid)/tick for a short. The clamp only moves the closing side towards its touch and never inside
        // or through it (so post-only is preserved); the adding side, the skew/inventory arithmetic and the layer
        // spacing behind the primary are untouched. `--close-give-ticks=0` joins the touch. Extra closing layers keep
        // their configured step behind the compressed primary, so the best live closing quote is the one within the
        // bound (the metric the P1-1a diagnosis is stated in).
        if (config_.risk.close_give_ct_on > 0 && close_give_active_ && position_ != 0 &&
            config_.quote.tick_size > 0.0)
        {
            const double tick = config_.quote.tick_size;
            const double slack = config_.risk.close_give_ticks * tick;
            if (position_ > 0)
            {
                const double touch_ask = grid_ceil(top.ask_price);
                ask_price = std::min(ask_price, touch_ask + slack);
                ask_price = std::max(touch_ask, ask_price);
            }
            else
            {
                const double touch_bid = grid_floor(top.bid_price);
                bid_price = std::max(bid_price, touch_bid - slack);
                bid_price = std::min(touch_bid, bid_price);
            }
        }

        // The conditional rule, applied before the price gate because it is about the situation rather than
        // about the quote: a one tick book cannot offer anything but the touch, and the touch is the fill that
        // resolves negative. Refusing it is a decision, and it is counted so the refusal can be attributed.
        if (config_.quote.min_spread_ticks > 0.0 &&
            (top.ask_price - top.bid_price) / config_.quote.tick_size < config_.quote.min_spread_ticks)
        {
            if (buy_quantity > 0 || sell_quantity > 0) ++config_.counters.min_spread_skips;
            buy_quantity = 0;
            sell_quantity = 0;
        }
        // The same rule read the other way: a touch at or past the ceiling means the book just widened (the one-tick
        // depth was swept), and the fill there resolves negative -- refuse the situation rather than the price.
        if (config_.quote.max_spread_ticks > 0.0 &&
            (top.ask_price - top.bid_price) / config_.quote.tick_size >= config_.quote.max_spread_ticks)
        {
            if (buy_quantity > 0 || sell_quantity > 0) ++config_.counters.max_spread_skips;
            buy_quantity = 0;
            sell_quantity = 0;
        }

        // The expected-value gate, applied per side. The edge a fill would capture is the distance from the
        // reference price, and the cost it has to cover is the maker fee expressed in ticks at that price,
        // plus, when the run asked for it, what passive fills at that distance have actually cost.
        const double reference_price = 0.5 * (top.bid_price + top.ask_price);
        // Phase C: the edge-cover/markout gate moved to decouple::plugins::apply_edge_cover_gate (same fee formula,
        // same far/near markout bucket, same strict `<` comparison and skip counters); the caller runs it only when
        // edge_cover_ticks > 0 or markout_cover is on, so both-at-zero leaves the documented path untouched.
        if (config_.quote.edge_cover_ticks > 0.0 || config_.quote.markout_cover)
        {
            decouple::plugins::EdgeCoverGateParams gate_params;
            gate_params.tick_size = config_.quote.tick_size;
            gate_params.multiplier = config_.quote.multiplier;
            gate_params.maker_fee_rate = config_.quote.maker_fee_rate;
            gate_params.fee_per_unit = config_.quote.fee_per_unit;
            gate_params.edge_cover_ticks = config_.quote.edge_cover_ticks;
            gate_params.markout_cover = config_.quote.markout_cover;
            gate_params.markout_cover_min_samples = config_.quote.markout_cover_min_samples;
            decouple::plugins::MarkoutCoverEstimate cover;
            cover.buy_far_ticks = markout_estimate_.buy_far_ticks;
            cover.buy_near_ticks = markout_estimate_.buy_near_ticks;
            cover.sell_far_ticks = markout_estimate_.sell_far_ticks;
            cover.sell_near_ticks = markout_estimate_.sell_near_ticks;
            cover.samples = markout_estimate_.samples;
            const auto gate = decouple::plugins::apply_edge_cover_gate(gate_params, cover, reference_price, bid_price,
                                                                      ask_price, buy_quantity, sell_quantity);
            config_.counters.edge_gate_skips += gate.edge_gate_skips;
            config_.counters.markout_gate_skips += gate.markout_gate_skips;
        }

        // The asymmetric refresh, applied after every other gate because it is about which side may go out now
        // rather than about whether to quote: a side that would move towards the market is held back until the fair
        // price has been still for the debounce, and a side that retreats is sent at once. Zero leaves the symmetric
        // behaviour every recorded run was measured with.
        if (config_.quote.advance_debounce_ms > 0 && last_view_ts_ > 0 &&
            (buy_quantity > 0 || sell_quantity > 0))
        {
            // The debounce is milliseconds of *book* time: the view clock is milliseconds on an OKX cut and
            // microseconds elsewhere, so the setting is turned into the clock's own unit. Measured 2026-11-26: without
            // this, a `--advance-debounce-ms=40` on the OKX cuts waited forty *seconds* for the fair price to settle,
            // which is the whole frozen cell's asymmetric-refresh arm reading a rule it was not labelled with.
            const uint64_t debounce_ts =
                config_.quote.advance_debounce_ms * clock_units_per_second(last_view_ts_) / 1'000ULL;
            const bool settled =
                fair_change_ts_ == 0 || last_view_ts_ - fair_change_ts_ >= debounce_ts;
            const double half_tick = 0.5 * config_.quote.tick_size;
            // The wind-down's closing side is exempt: its move towards the touch is not a chase, it is a deadline, and the
            // debounce would otherwise hold the skew back for as long as the fair price keeps moving -- which on a
            // two-hour book is most of the last fifteen minutes. Only a run that asked for the wind-down is affected, so
            // every arm measured without it reads exactly what it did.
            const bool closing_buy = wind_down > 0.0 && position_ < 0;
            const bool closing_sell = wind_down > 0.0 && position_ > 0;
            if (!settled)
            {
                if (!closing_buy && buy_quantity > 0 && last_placed_bid_ > 0.0 &&
                    bid_price > last_placed_bid_ + half_tick)
                {
                    ++config_.counters.advance_skips;
                    buy_quantity = 0;
                }
                if (!closing_sell && sell_quantity > 0 && last_placed_ask_ > 0.0 &&
                    ask_price < last_placed_ask_ - half_tick)
                {
                    ++config_.counters.advance_skips;
                    sell_quantity = 0;
                }
            }
        }

        // M4 layer allocation (--layer-frac=F, replay-only; frozen protocol §6): Base's per-side total is T = 2*q_base
        // (primary + extra layer, both q_base); the split sends L1 at the primary price and L2 at the layer-1 price (one
        // tick deeper). T=0 -> none; T=1 -> (1,0); T>=2 -> L1=clamp(round(F*T),1,T-1), L2=T-L1. F=0.50 with even T
        // reproduces Base's two orders exactly. `q` is the Base per-order clip in engine units, converted to contracts.
        uint64_t buy_l1 = buy_quantity, buy_l2 = 0, sell_l1 = sell_quantity, sell_l2 = 0;
        const bool m4_split = config_.risk.layer_frac > 0.0 && config_.quote.extra_layers >= 1 && config_.quote.tick_size > 0.0;
        if (m4_split)
        {
            const double upc = config_.quote.units_per_contract > 0.0 ? config_.quote.units_per_contract : 1.0;
            const auto split_units = [&](uint64_t q) -> std::pair<uint64_t, uint64_t>
            {
                if (q == 0) return {0, 0};
                const int64_t q_ct = static_cast<int64_t>(std::llround(static_cast<double>(q) / upc));
                const auto [l1, l2] = iteration::layer_split_contracts(2 * q_ct, config_.risk.layer_frac);
                const uint64_t unit = static_cast<uint64_t>(std::llround(upc));
                return {static_cast<uint64_t>(l1) * unit, static_cast<uint64_t>(l2) * unit};
            };
            const auto [b1, b2] = split_units(buy_quantity); buy_l1 = b1; buy_l2 = b2;
            const auto [s1, s2] = split_units(sell_quantity); sell_l1 = s1; sell_l2 = s2;
        }
        const uint64_t buy_primary = m4_split ? buy_l1 : buy_quantity;
        const uint64_t sell_primary = m4_split ? sell_l1 : sell_quantity;

        // The depth cap (--max-depth-ratio): no rung may be larger than a share of the same side's displayed touch size,
        // and a size above the cap is split into rungs one step behind each other rather than sent as one large order the
        // book has to absorb. `rungs_for` returns one rung of the whole size when the ratio is off, so a run that does
        // not ask reads exactly what it did.
        const auto depth_cap = [&](uint64_t want, bool buy) -> uint64_t
        {
            if (config_.quote.max_depth_ratio <= 0.0) return want;
            const uint64_t displayed = buy ? top.bid_size : top.ask_size;
            const auto share =
                static_cast<uint64_t>(config_.quote.max_depth_ratio * static_cast<double>(displayed));
            return std::max(config_.quote.min_order_quantity, share);
        };
        const auto rungs_for = [&](uint64_t want, uint64_t cap) -> std::pair<uint64_t, uint64_t>
        {
            if (cap == 0 || want <= cap) return {1, want};
            const uint64_t needed = (want + cap - 1) / cap;
            const uint64_t rungs = std::min(std::max<uint64_t>(1, config_.quote.depth_ladder_max), needed);
            return {rungs, cap};
        };
        const auto [buy_rungs, buy_rung_quantity] = rungs_for(buy_primary, depth_cap(buy_primary, true));
        const auto [sell_rungs, sell_rung_quantity] = rungs_for(sell_primary, depth_cap(sell_primary, false));
        if (config_.quote.max_depth_ratio > 0.0)
        {
            const uint64_t buy_placed = buy_quantity == 0 ? 0 : std::min(buy_quantity, buy_rungs * buy_rung_quantity);
            const uint64_t sell_placed =
                sell_quantity == 0 ? 0 : std::min(sell_quantity, sell_rungs * sell_rung_quantity);
            config_.counters.depth_capped_rungs += (buy_quantity > 0 ? buy_rungs : 0) + (sell_quantity > 0 ? sell_rungs : 0);
            config_.counters.depth_unquoted_quantity += (buy_quantity - buy_placed) + (sell_quantity - sell_placed);
        }
        const double depth_step = config_.quote.tick_size;

        if (buy_primary > 0)
        {
            for (uint64_t rung = 0; rung < buy_rungs; ++rung)
            {
                // Never more than the cap a rung: when the allowed rungs cannot hold the whole size the excess is
                // dropped *and counted*, because a ladder whose last rung is twice the cap is the fixed size again.
                const uint64_t quantity =
                    std::min(buy_rung_quantity, buy_primary - buy_rung_quantity * rung);
                if (quantity == 0) break;
                const double price = bid_price - static_cast<double>(rung) * depth_step;
                if (price <= 0.0) break;
                orders.emplace_back(Side::Buy, symbol, price, quantity, 0);
            }
            // The primary is what the next requote is compared against, whatever the layers behind it did.
            last_placed_bid_ = bid_price;
        }
        if (sell_primary > 0)
        {
            for (uint64_t rung = 0; rung < sell_rungs; ++rung)
            {
                const uint64_t quantity =
                    std::min(sell_rung_quantity, sell_primary - sell_rung_quantity * rung);
                if (quantity == 0) break;
                orders.emplace_back(Side::Sell, symbol, ask_price + static_cast<double>(rung) * depth_step,
                                    quantity, 0);
            }
            last_placed_ask_ = ask_price;
        }
        // M4: the extra-layer quantity at Base's layer-1 price (one tick deeper), after the primary orders.
        if (m4_split)
        {
            const double step = config_.quote.tick_size;
            if (buy_l2 > 0 && bid_price - step > 0.0)
            {
                orders.emplace_back(Side::Buy, symbol, bid_price - step, buy_l2, 0);
                orders.back().clip = 2;
            }
            if (sell_l2 > 0)
            {
                orders.emplace_back(Side::Sell, symbol, ask_price + step, sell_l2, 0);
                orders.back().clip = 2;
            }
        }
        // Inventory-conditional layer gating (--layer-gate-pos-frac=F): once |position|/inventory_limit reaches F the
        // adding side's extra layers are skipped while its primary quote stays; the closing side keeps both layers.
        const bool layer_gate_long = config_.risk.layer_gate_pos_frac > 0.0 && position_ > 0 && risk_limit() > 0 &&
                                     static_cast<double>(position_) / static_cast<double>(risk_limit()) >=
                                         config_.risk.layer_gate_pos_frac;
        const bool layer_gate_short = config_.risk.layer_gate_pos_frac > 0.0 && position_ < 0 && risk_limit() > 0 &&
                                      static_cast<double>(-position_) / static_cast<double>(risk_limit()) >=
                                          config_.risk.layer_gate_pos_frac;
        for (uint64_t layer = 1; layer <= (m4_split ? uint64_t{0} : config_.quote.extra_layers); ++layer)
        {
            // The layer's own step: one tick by default, or a basis-point distance when the run asks for one. The tick
            // form is the collapse the fine-tick instruments show -- a 0.76 bps tick puts "one more tick" almost on the
            // first layer's price -- so the basis-point form is rounded outward to the grid and floored at one tick.
            double step = static_cast<double>(layer) * config_.quote.tick_size;
            if (config_.quote.layer_step_bps > 0.0 && config_.quote.tick_size > 0.0 && fair_price > 0.0)
            {
                const double asked = static_cast<double>(layer) * config_.quote.layer_step_bps / 1e4 * fair_price;
                step = std::max(config_.quote.tick_size, grid_ceil(asked));
            }
            if (buy_quantity > 0 && !layer_gate_long && bid_price - step > 0.0)
            {
                orders.emplace_back(Side::Buy, symbol, bid_price - step, buy_quantity, 0);
                orders.back().clip = layer + 1;
            }
            if (sell_quantity > 0 && !layer_gate_short)
            {
                orders.emplace_back(Side::Sell, symbol, ask_price + step, sell_quantity, 0);
                orders.back().clip = layer + 1;
            }
        }
        // P1-1a side-only reprice handoff: emit only the sides that hold no working order (the side with a resting
        // quote keeps it and is not duplicated), and clear the handoff. `last_placed_*` of a still-working side is
        // left at the price that resting order was actually placed at, so its next debounce comparison is unchanged.
        if (close_give_placement)
        {
            const bool buy_working = has_working_order(Side::Buy);
            const bool sell_working = has_working_order(Side::Sell);
            const double placed_bid_before = last_placed_bid_;
            const double placed_ask_before = last_placed_ask_;
            std::erase_if(orders, [&](const StrategyOrder& order)
                          {
                              return (order.side == Side::Buy && buy_working) ||
                                     (order.side == Side::Sell && sell_working);
                          });
            if (buy_working) last_placed_bid_ = placed_bid_before;
            if (sell_working) last_placed_ask_ = placed_ask_before;
            close_give_reprice_ = false;
            close_give_reprice_side_ = Side::Unknown;
        }
        if (!orders.empty())
        {
            last_fair_price_ = fair_price;
            last_market_mid_ = (top.bid_price + top.ask_price) / 2.0;
            quote_age_ = 0;
            queue_activity_ = 0;
            queue_hold_count_ = 0;
            maybe_log_iteration(true);
        }
        return orders;
    }

    struct TradeVolume
    {
        Side side;
        uint64_t quantity;
    };

    // ---------------------------------------------------------------------------------------------------------
    // The default-off I1/I2/I3 policy (Phase 0, owner round 8).  Every value here is computed from the shadow L1
    // state and this view; the arithmetic itself is `exchange/iteration_policy.h` so a unit test pins the same
    // formula.  With no policy flag on this resets the effective values to the configured ones and logs nothing,
    // so the off path is the old quoting path exactly.
    // ---------------------------------------------------------------------------------------------------------
    void update_iteration(const std::string& symbol, const TopOfBook& top, double fair_price)
    {
        const auto& pol = config_.policy;
        it_logged_this_view_ = false;
        const double ref_price = 0.5 * (top.bid_price + top.ask_price);
        eff_limit_ = config_.risk.inventory_limit;
        eff_comfort_ = config_.risk.skew_limit > 0 ? config_.risk.skew_limit : config_.risk.inventory_limit;
        eff_clip_ = config_.quote.order_size;
        eff_clip_buy_ = 0;
        eff_clip_sell_ = 0;
        dyn_active_ = false;
        policy_half_width_ = 0.0;
        it_i3_active_ = true;
        it_keep_skew_ = false;
        it_inv_frac_ = 0.0;
        it_q_over_l0_ = 0.0;
        it_l_max_usd_ = 0.0;
        it_l0_ct_ = 0.0;
        // The I1 merged rule's room lock rides with the thin-book cap; Chain 1 (`--usd-cap-k`) turns it on too, so
        // |position| + same-side working + new clip <= L0_ct(P) is preserved (the cap is then enforced, not only
        // gated at the boundary). With --own-share-cap off and --usd-cap-k off this is the old target-notional path.
        it_p1_on_ = pol.target_notional_usd > 0.0 && (pol.own_share_cap > 0.0 || pol.usd_cap_k > 0.0);
        it_own_share_cap_ = pol.own_share_cap;
        it_q_med_window_sec_ = pol.q_med_window_sec;
        it_clip_target_ct_ = 0.0;
        it_clip_bid_ct_ = 0.0;
        it_clip_ask_ct_ = 0.0;
        it_q_med_bid_ = 0.0;
        it_q_med_ask_ = 0.0;
        it_q_samples_bid_ = 0;
        it_q_samples_ask_ = 0;
        it_q_med_fallback_ = 0;
        it_room_bid_ct_ = -1.0;
        it_room_ask_ct_ = -1.0;
        it_working_bid_ct_ = 0.0;
        it_working_ask_ct_ = 0.0;
        it_orders_per_side_ = 1;
        v2_das_this_view_ = false;
        v2_h2_this_view_ = false;
        v2_h2_cancel_add_bid_ = false;
        v2_h2_cancel_add_ask_ = false;
        it_inv_ratio_ = 0.0;
        it_skew_ratio_ = 0.0;
        it_skew_curve_ = 0;
        it_skew_power_ = 2.0;
        it_skew_knee_frac_ = 0.5;
        it_share_bound_ = 0;
        it_room_bound_ = 0;
        size_mode_active_ = false;
        if (!pol.any())
        {
            l5_silent_ = false;
            return;
        }
        const bool was_silent = l5_silent_;
        const double tb = iteration::tick_bps_at(config_.quote.tick_size, ref_price);
        const double upc = config_.quote.units_per_contract > 0.0 ? config_.quote.units_per_contract : 1.0;
        // USD notional of one contract = P * contract_size * multiplier: OKX contract_size is the ctVal in tokens
        // (10 for UP/DNA/NES, 100 for OL) and multiplier is 1; the futures' multiplier is the USD-per-price-point one.
        const double ct_val = (config_.quote.contract_size > 0.0 ? config_.quote.contract_size : 1.0) *
                              (config_.quote.multiplier > 0.0 ? config_.quote.multiplier : 1.0);
        // Chain 1 USD-ized cap (replay-only, default off): L_max,USD = K*N0 and the per-view contract cap
        // L0_ct(P) = max(1, floor(K*N0/(P*ctVal))) at the reference mid P the I1 clip also reads (causal, no
        // look-ahead). L0_eff feeds risk_limit() and the A-S comfort (unless an explicit --skew-limit decouples it),
        // so the hard cap, clip taper, room lock, gates and the A-S ratio all share one denominator. With the flag off
        // the base is the configured contract cap and nothing below changes.
        int64_t l0_base_units = config_.risk.inventory_limit;
        int64_t c0_base_units = config_.risk.skew_limit > 0 ? config_.risk.skew_limit : config_.risk.inventory_limit;
        double usd_cap_l0_ct = 0.0;
        if (pol.usd_cap_k > 0.0 && pol.target_notional_usd > 0.0 && ref_price > 0.0 && ct_val > 0.0)
        {
            const int64_t l0_ct = iteration::usd_cap_contracts(pol.usd_cap_k, pol.target_notional_usd, ref_price,
                                                              ct_val);
            if (l0_ct > 0)
            {
                l0_base_units = static_cast<int64_t>(std::llround(static_cast<double>(l0_ct) * upc));
                c0_base_units = config_.risk.skew_limit > 0 ? config_.risk.skew_limit : l0_base_units;
                eff_limit_ = l0_base_units;
                eff_comfort_ = c0_base_units;
                usd_cap_l0_ct = static_cast<double>(l0_ct);
                it_l_max_usd_ = iteration::usd_cap_l_max_usd(pol.usd_cap_k, pol.target_notional_usd);
            }
        }
        // V2 Module 2 H2 (risk/exposure normalizer): dimensionless target / rate-limited L_max from the robust state,
        // then the clip and L0 are bound to the remaining --max-exposure-usd room BEFORE fills.  Adding-side room is
        // l0_ct - |pos| - working; the reducing side is never room-locked; P1 room lock + risk pipeline stay outer.
        if (config_.v2_das.h2 && v2_depth_valid_ && v2_h2_state_.valid && config_.v2_das.h2_ready() &&
            pol.target_notional_usd > 0.0 && pol.usd_cap_k > 0.0 && ref_price > 0.0 && ct_val > 0.0 &&
            config_.quote.tick_size > 0.0)
        {
            const int64_t min_ct = std::max<int64_t>(
                1, static_cast<int64_t>(std::ceil(static_cast<double>(config_.quote.min_order_quantity) / upc)));
            const int64_t lot = static_cast<int64_t>(std::max<uint64_t>(1, config_.quote.lot_size));
            const uint64_t unit = static_cast<uint64_t>(std::llround(upc));
            uint64_t orders_per_side = 1 + config_.quote.extra_layers;
            if (config_.quote.max_depth_ratio > 0.0)
                orders_per_side *= std::max<uint64_t>(1, config_.quote.depth_ladder_max);
            const auto working_units = [&](Side side) -> double
            {
                double total = 0.0;
                for (const auto& entry : open_orders_)
                    if (entry.second.side == side) total += static_cast<double>(entry.second.quantity);
                return total;
            };
            v2_das::H2ExposureInputs ein{};
            ein.target_bid_usd = v2_h2_state_.target_bid_usd;
            ein.target_ask_usd = v2_h2_state_.target_ask_usd;
            ein.lmax_usd = v2_h2_state_.lmax_usd;
            ein.ref_price = ref_price;
            ein.ct_val = ct_val;
            ein.upc = upc;
            ein.exposure_ceiling_usd = config_.v2_das.exposure_ceiling_usd;
            ein.exposure_headroom_frac = config_.v2_das.exposure_headroom_frac;
            ein.min_ct = min_ct;
            ein.lot = lot;
            ein.position_units = static_cast<double>(position_);
            ein.working_bid_units = working_units(Side::Buy);
            ein.working_ask_units = working_units(Side::Sell);
            ein.orders_per_side = orders_per_side;
            v2_h2_exp_ = v2_das::exposure_clips_h2(config_.v2_das, ein);
            if (v2_h2_exp_.valid)
            {
                if (config_.v2_das.h2b)
                {
                    // H2b (a): cancel resting adds when the current room (per-order room x N) can no longer fund
                    // them, or when the per-order room cannot fund the minimum; adds only, never a forced sale.
                    const double working_bid_ct = ein.working_bid_units / upc;
                    const double working_ask_ct = ein.working_ask_units / upc;
                    const int64_t n_orders = static_cast<int64_t>(std::max<uint64_t>(1, orders_per_side));
                    const int64_t total_room_bid = v2_h2_exp_.room_bid_ct * n_orders;
                    const int64_t total_room_ask = v2_h2_exp_.room_ask_ct * n_orders;
                    if (position_ >= 0 && working_bid_ct > 0.0 &&
                        (static_cast<double>(total_room_bid) < working_bid_ct || v2_h2_exp_.room_bid_ct < min_ct))
                    {
                        request_cancel_side(Side::Buy);
                        v2_h2_cancel_add_bid_ = true;
                    }
                    if (position_ <= 0 && working_ask_ct > 0.0 &&
                        (static_cast<double>(total_room_ask) < working_ask_ct || v2_h2_exp_.room_ask_ct < min_ct))
                    {
                        request_cancel_side(Side::Sell);
                        v2_h2_cancel_add_ask_ = true;
                    }
                }
                l0_base_units = v2_h2_exp_.l0_ct * static_cast<int64_t>(unit);
                c0_base_units = l0_base_units;
                eff_limit_ = l0_base_units;
                eff_comfort_ = l0_base_units;
                usd_cap_l0_ct = static_cast<double>(v2_h2_exp_.l0_ct);
                it_l_max_usd_ = v2_h2_state_.lmax_usd;
                v2_lmax_ct_ = v2_h2_exp_.lmax_ct;
                v2_l0_ct_ = v2_h2_exp_.l0_ct;
                v2_l0_usd_ = v2_h2_exp_.l0_usd;
                v2_clip_buy_units_ = static_cast<uint64_t>(std::max<int64_t>(0, v2_h2_exp_.clip_bid_ct)) * unit;
                v2_clip_sell_units_ = static_cast<uint64_t>(std::max<int64_t>(0, v2_h2_exp_.clip_ask_ct)) * unit;
                v2_das_this_view_ = true;
                v2_h2_this_view_ = true;
                v2_bound_mask_ |= static_cast<uint32_t>(v2_h2_exp_.exposure_bound ? 1 : 0) |
                                  static_cast<uint32_t>(v2_h2_exp_.room_bound_bid ? 4 : 0) |
                                  static_cast<uint32_t>(v2_h2_exp_.room_bound_ask ? 8 : 0);
            }
        }
        // LEGACY V2 DAS (5faae2c; diagnostic only when H2 is on): arm only when the module is on, the view's
        // depth/turnover produced valid outputs, and the I1/P1 USD-cap path is present.  The outputs replace the
        // per-order target and the symmetric L_max (USD): contract conversion uses the instrument's own ctVal/upc;
        // the existing room lock, exposure ceiling and kill switch stay outer.  No per-coin arithmetic here.
        else if (!config_.v2_das.h2 && config_.v2_das.armed() && v2_depth_valid_ && v2_out_.valid &&
                 pol.target_notional_usd > 0.0 && pol.usd_cap_k > 0.0 && ref_price > 0.0 && ct_val > 0.0 &&
                 config_.quote.tick_size > 0.0)
        {
            const int64_t min_ct = std::max<int64_t>(
                1, static_cast<int64_t>(std::ceil(static_cast<double>(config_.quote.min_order_quantity) / upc)));
            const int64_t lot = static_cast<int64_t>(std::max<uint64_t>(1, config_.quote.lot_size));
            const int64_t tgt_bid_ct = iteration::target_notional_contracts(v2_out_.target_bid_usd, ref_price, ct_val,
                                                                             min_ct, 0, lot);
            const int64_t tgt_ask_ct = iteration::target_notional_contracts(v2_out_.target_ask_usd, ref_price, ct_val,
                                                                             min_ct, 0, lot);
            const int64_t lmax_ct = std::max<int64_t>(
                1, static_cast<int64_t>(std::floor(v2_out_.lmax_usd / (ref_price * ct_val) + 1e-9)));
            const int64_t clip_bid_ct = std::min(tgt_bid_ct, lmax_ct);
            const int64_t clip_ask_ct = std::min(tgt_ask_ct, lmax_ct);
            const uint64_t unit = static_cast<uint64_t>(std::llround(upc));
            l0_base_units = lmax_ct * static_cast<int64_t>(unit);
            c0_base_units = l0_base_units;
            eff_limit_ = l0_base_units;
            eff_comfort_ = l0_base_units;
            usd_cap_l0_ct = static_cast<double>(lmax_ct);
            it_l_max_usd_ = v2_out_.lmax_usd;
            v2_lmax_ct_ = lmax_ct;
            v2_clip_buy_units_ = static_cast<uint64_t>(std::max<int64_t>(0, clip_bid_ct)) * unit;
            v2_clip_sell_units_ = static_cast<uint64_t>(std::max<int64_t>(0, clip_ask_ct)) * unit;
            v2_das_this_view_ = true;
        }
        const double sigma_short = shadow_ != nullptr ? shadow_->sigma_short_bps(symbol) : 0.0;
        const bool sigma_warm = sigma_short > 0.0;
        const double rv15 = shadow_ != nullptr ? shadow_->rv15_bps_min(symbol) : 0.0;
        const bool rv15_warm = rv15 > 0.0;
        // The would-be quote prices the diagnostic queue is read at: the configured half-width (or the bps form).
        double base_ticks = config_.quote.tick_size > 0.0 ? config_.quote.base_spread / config_.quote.tick_size : 3.0;
        if (config_.quote.base_spread_bps > 0.0 && config_.quote.tick_size > 0.0 && tb > 0.0)
            base_ticks = std::max(config_.quote.explicit_venue_tick ? 1.0 : 2.0,
                                  std::round(config_.quote.base_spread_bps / tb));
        if (!(base_ticks > 0.0)) base_ticks = 3.0;
        const double half = base_ticks * config_.quote.tick_size;
        // The diagnostic queue is read at the tick-grid quote prices the target arithmetic floors/ceils to (a mid can
        // be a half-tick; an off-grid lookup would miss every level and log q=0).
        const double tick = config_.quote.tick_size;
        const double bid_px = tick > 0.0 ? std::floor((fair_price - half) / tick + 1e-9) * tick : fair_price - half;
        const double ask_px = tick > 0.0 ? std::ceil((fair_price + half) / tick - 1e-9) * tick : fair_price + half;
        const double q_bid = shadow_ != nullptr ? shadow_->queue_ahead_contracts(symbol, Side::Buy, bid_px) : 0.0;
        const double q_ask = shadow_ != nullptr ? shadow_->queue_ahead_contracts(symbol, Side::Sell, ask_px) : 0.0;
        const double q_ct = std::min(q_bid, q_ask);
        const double as5 = iteration::as5_q_bps(q_ct);
        const double eas = iteration::e_as_bps(tb, q_ct);

        // I1 size: TargetNotional / (P * ct_val) in contracts -> engine units, clipped to the instrument's lot and
        // minimum; the clip is not scaled by I3.  Owner P1 (2026-12-20): the merged rule adds the thin-book
        // own-share cap (S_MAX * q_med) and the room lock (L0 - |position|, adding side) on top of this target
        // clip; both are applied after the I3 block below, and with --own-share-cap off this path is the old one.
        double c0_units = static_cast<double>(config_.quote.order_size);
        double c0_units_buy = c0_units;
        double c0_units_sell = c0_units;
        double target_ct_d = 0.0;
        if (pol.target_notional_usd > 0.0 && ref_price > 0.0 && config_.quote.tick_size > 0.0)
        {
            const int64_t min_ct = std::max<int64_t>(
                1, static_cast<int64_t>(std::ceil(static_cast<double>(config_.quote.min_order_quantity) / upc)));
            const int64_t lot = static_cast<int64_t>(std::max<uint64_t>(1, config_.quote.lot_size));
            const int64_t target_ct =
                iteration::target_notional_contracts(pol.target_notional_usd, ref_price, ct_val, min_ct, 0, lot);
            if (target_ct > 0)
            {
                c0_units = static_cast<double>(target_ct) * upc;
                c0_units_buy = c0_units;
                c0_units_sell = c0_units;
                target_ct_d = static_cast<double>(target_ct);
                size_mode_active_ = true;
            }
        }
        if (v2_das_this_view_)
        {
            c0_units_buy = static_cast<double>(v2_clip_buy_units_);
            c0_units_sell = static_cast<double>(v2_clip_sell_units_);
            c0_units = std::max(c0_units_buy, c0_units_sell);
            target_ct_d = upc > 0.0 ? c0_units / upc : 0.0;
            size_mode_active_ = true;
        }
        eff_clip_buy_ = static_cast<uint64_t>(std::llround(std::max(0.0, c0_units_buy)));
        eff_clip_sell_ = static_cast<uint64_t>(std::llround(std::max(0.0, c0_units_sell)));
        eff_clip_ = std::max(eff_clip_buy_, eff_clip_sell_);

        // I1 spread: delta0 from sigma_short (bps/sqrt(s), 30 s EWMA); until sigma is warm the configured spread stays.
        it_delta0_bps_ = 0.0;
        it_delta0_ticks_ = 0;
        if (pol.delta0_spread && sigma_warm && tb > 0.0)
        {
            it_delta0_bps_ = iteration::delta0_bps(tb, sigma_short, q_ct);
            it_delta0_ticks_ = iteration::delta0_ticks(tb, sigma_short, q_ct);
            policy_half_width_ = static_cast<double>(it_delta0_ticks_);
        }

        // I3 budget: rv15 (bps/sqrt(min), trailing 15 min) drives s; L_eff tightens the cap, C_eff the skew comfort;
        // the clip is untouched (capped at L_eff only if a tightened cap would fall below it).
        it_s_ = 1.0;
        double l0_ct = 0.0, l_eff_ct = 0.0, c0_ct = 0.0, c_eff_ct = 0.0;
        if (pol.dyn_budget)
        {
            dyn_active_ = true;
            l0_ct = l0_base_units > 0 ? static_cast<double>(l0_base_units) / upc : 0.0;
            // C0 = the seat's own dyn-off skew comfort (skew_limit when set, else the inventory cap: UP 50, NES 50,
            // DNA 147), so the budget only ever TIGHTENS the comfort: at s >= 1 C_eff = C0 (unchanged), and below
            // that C_eff = round(C0*s) (DNA at s=0.5 -> 74).  With the budget on z = q/C_eff; with it off,
            // position_ratio keeps the same configured comfort.  With Chain 1 on, L0/C0 are the USD-derived cap and
            // its comfort (both already in l0_base_units / c0_base_units).
            c0_ct = static_cast<double>(c0_base_units) / upc;
            // Line-C condition arms (replay-only; defaults = the always-on behaviour).  `activate=inventory`:
            // active only when rv15 > sigma_ref AND |position|/L0 >= inv_frac, else s = 1 (L_eff = L0,
            // C_eff = C0).  `keep_skew_at_l0`: the skew denominator stays at the configured comfort (C_eff = C0; for
            // UP z = q/50 = q/L0) while only L_eff scales.  q is the signed position in contracts, L0 the cap.
            const double q_over_l0 = l0_base_units > 0
                                         ? static_cast<double>(position_) /
                                               static_cast<double>(l0_base_units)
                                         : 0.0;
            it_inv_frac_ = pol.dyn_budget_activate_inv_frac;
            it_q_over_l0_ = q_over_l0;
            it_keep_skew_ = pol.dyn_budget_keep_skew_at_l0;
            bool active = true;
            if (pol.dyn_budget_activate_inventory)
            {
                const bool vol_ok = rv15_warm && rv15 > pol.dyn_budget_vol_ref_bps;
                const bool deep_ok =
                    l0_base_units > 0 &&
                    std::abs(static_cast<double>(position_)) >=
                        pol.dyn_budget_activate_inv_frac * static_cast<double>(l0_base_units);
                active = vol_ok && deep_ok;
            }
            it_i3_active_ = active;
            it_s_ = active && rv15_warm ? iteration::dyn_scale_from_rv15(rv15, pol.dyn_budget_vol_ref_bps,
                                                                         pol.dyn_budget_lo, pol.dyn_budget_hi)
                                        : 1.0;
            const int64_t l_eff = iteration::dyn_contracts(static_cast<int64_t>(std::llround(l0_ct)), it_s_);
            const int64_t c_eff = pol.dyn_budget_keep_skew_at_l0
                                      ? static_cast<int64_t>(std::llround(c0_ct))
                                      : iteration::dyn_contracts(static_cast<int64_t>(std::llround(c0_ct)), it_s_);
            l_eff_ct = static_cast<double>(l_eff);
            c_eff_ct = static_cast<double>(c_eff);
            if (l_eff > 0) eff_limit_ = static_cast<int64_t>(std::llround(l_eff_ct * upc));
            if (c_eff > 0) eff_comfort_ = static_cast<int64_t>(std::llround(c_eff_ct * upc));
            if (eff_limit_ > 0)
            {
                const uint64_t cap = static_cast<uint64_t>(eff_limit_);
                if (eff_clip_buy_ > cap) eff_clip_buy_ = cap;
                if (eff_clip_sell_ > cap) eff_clip_sell_ = cap;
                eff_clip_ = std::max(eff_clip_buy_, eff_clip_sell_);
            }
        }

        // Owner P1 (2026-12-20) merged rule on the I1 target-notional path: clip = min(target, S_MAX*q_med, room)
        // per side, where q_med is the per-side rolling median of the displayed queue ahead at the side's candidate
        // quote price over the trailing q_med_window_sec seconds and room = L0 - |position| is the adding side's
        // remaining room (L0 = the effective cap, so I3's tighter L_eff is respected; a reducing/exit side is never
        // room-locked).  The q samples are the q_bid/q_ask this view read at the unskewed base quote prices; the
        // estimator warms once the window holds >=3 samples and covers W/2 seconds, before which it falls back to
        // the instantaneous q.  q_med <= 0 leaves the share cap inactive (an empty level cannot define a share).
        if (it_p1_on_)
        {
            const int64_t min_ct = std::max<int64_t>(
                1, static_cast<int64_t>(std::ceil(static_cast<double>(config_.quote.min_order_quantity) / upc)));
            const int64_t lot = static_cast<int64_t>(std::max<uint64_t>(1, config_.quote.lot_size));
            const int64_t win_ms = std::max<int64_t>(1000, static_cast<int64_t>(
                                                                std::llround(pol.q_med_window_sec * 1000.0)));
            const int64_t now_ms = static_cast<int64_t>(last_view_ts_);
            const double window_span_ms = static_cast<double>(win_ms) * 0.5;
            auto update_side = [&](std::deque<std::pair<int64_t, double>>& samples, double q_instant,
                                   double& q_med_out, int& samples_out, bool& fallback_out) {
                samples.emplace_back(now_ms, std::max(0.0, q_instant));
                while (!samples.empty() && now_ms - samples.front().first > win_ms) samples.pop_front();
                samples_out = static_cast<int>(samples.size());
                const double span = samples.empty() ? 0.0 : static_cast<double>(now_ms - samples.front().first);
                const bool warm = samples.size() >= 3 && span >= window_span_ms;
                if (warm)
                {
                    std::vector<double> v;
                    v.reserve(samples.size());
                    for (const auto& smp : samples) v.push_back(smp.second);
                    q_med_out = iteration::sample_median(std::move(v));
                    fallback_out = false;
                }
                else
                {
                    q_med_out = std::max(0.0, q_instant);
                    fallback_out = true;
                }
            };
            bool fb_bid = false, fb_ask = false;
            update_side(q_samples_bid_, q_bid, it_q_med_bid_, it_q_samples_bid_, fb_bid);
            update_side(q_samples_ask_, q_ask, it_q_med_ask_, it_q_samples_ask_, fb_ask);
            // Room lock (owner P1 fix, 2026-12-20): room = L0 - |position| - same-side working/pending order qty, per
            // side.  `open_orders_` is the working set from submit (before the venue ack) through the terminal report,
            // and a partial fill reduces its remaining quantity, so summing its same-side quantity nets out every order
            // that could still fill on that side (resting quotes, a second layer, a submitted-not-yet-acked order, the
            // order this view will cancel/amend -- all conservative).  A fill moves quantity from working to position,
            // a cancel drops working, a reducing fill drops |position|, so the lock preserves
            //   |position| + same-side working + new clip <= L0
            // and the live/replay max inventory cannot exceed L0 (the old per-decision lock overshot to 76/85/98 ct on
            // L0 69).  Adding side only: long/flat adds with a buy, short/flat with a sell; reducing/exit never locked.
            auto working_units = [&](Side side) {
                uint64_t total = 0;
                for (const auto& entry : open_orders_)
                    if (entry.second.side == side) total += entry.second.quantity;
                return total;
            };
            // The view sends 1 primary + extra_layers orders per side (and up to depth_ladder_max rungs when the depth
            // ladder is on), all the same quantity; the room is split across them so the total new add cannot cross
            // the room.  With no extra layer this is exactly the owner's room = L0 - |pos| - working.
            uint64_t orders_per_side = 1 + config_.quote.extra_layers;
            if (config_.quote.max_depth_ratio > 0.0)
                orders_per_side *= std::max<uint64_t>(1, config_.quote.depth_ladder_max);
            const uint64_t position_units = static_cast<uint64_t>(position_ >= 0 ? position_ : -position_);
            auto total_room_ct = [&](Side side) -> int64_t {
                if (!(eff_limit_ > 0) || !(upc > 0.0)) return -1;
                const uint64_t held = position_units + working_units(side);
                const uint64_t room_units =
                    static_cast<uint64_t>(eff_limit_) > held ? static_cast<uint64_t>(eff_limit_) - held : 0;
                return static_cast<int64_t>(std::floor(static_cast<double>(room_units) / upc + 1e-9));
            };
            // The room lock is the adding side's only: long/flat adds with a buy, short/flat with a sell; the
            // reducing/exit side is never room-locked (its room is -1 = no lock).
            const int64_t room_bid = position_ < 0 ? -1
                                                    : iteration::adding_room_contracts(eff_limit_, position_,
                                                                                       working_units(Side::Buy), upc,
                                                                                       orders_per_side);
            const int64_t room_ask = position_ > 0 ? -1
                                                    : iteration::adding_room_contracts(eff_limit_, position_,
                                                                                       working_units(Side::Sell), upc,
                                                                                       orders_per_side);
            const int64_t working_bid_ct = static_cast<int64_t>(
                std::llround(static_cast<double>(working_units(Side::Buy)) / upc));
            const int64_t working_ask_ct = static_cast<int64_t>(
                std::llround(static_cast<double>(working_units(Side::Sell)) / upc));
            const int64_t total_room_bid_ct = position_ < 0 ? -1 : total_room_ct(Side::Buy);
            const int64_t total_room_ask_ct = position_ > 0 ? -1 : total_room_ct(Side::Sell);
            int64_t base_bid = static_cast<int64_t>(std::llround(static_cast<double>(eff_clip_buy_) / upc));
            int64_t base_ask = static_cast<int64_t>(std::llround(static_cast<double>(eff_clip_sell_) / upc));
            if (base_bid <= 0) base_bid = static_cast<int64_t>(std::llround(static_cast<double>(config_.quote.order_size) / upc));
            if (base_ask <= 0) base_ask = static_cast<int64_t>(std::llround(static_cast<double>(config_.quote.order_size) / upc));
            bool sb_bid = false, rb_bid = false, fb2_bid = false;
            bool sb_ask = false, rb_ask = false, fb2_ask = false;
            const int64_t clip_bid = iteration::p1_clip_contracts(base_bid, it_q_med_bid_, pol.own_share_cap, room_bid,
                                                                  lot, min_ct, &sb_bid, &rb_bid, &fb2_bid);
            const int64_t clip_ask = iteration::p1_clip_contracts(base_ask, it_q_med_ask_, pol.own_share_cap, room_ask,
                                                                  lot, min_ct, &sb_ask, &rb_ask, &fb2_ask);
            eff_clip_buy_ = static_cast<uint64_t>(clip_bid) * static_cast<uint64_t>(std::llround(upc));
            eff_clip_sell_ = static_cast<uint64_t>(clip_ask) * static_cast<uint64_t>(std::llround(upc));
            eff_clip_ = std::max(eff_clip_buy_, eff_clip_sell_);
            size_mode_active_ = true;
            it_clip_target_ct_ = target_ct_d;
            it_clip_bid_ct_ = static_cast<double>(clip_bid);
            it_clip_ask_ct_ = static_cast<double>(clip_ask);
            it_room_bid_ct_ = static_cast<double>(total_room_bid_ct);
            it_room_ask_ct_ = static_cast<double>(total_room_ask_ct);
            it_working_bid_ct_ = static_cast<double>(working_bid_ct);
            it_working_ask_ct_ = static_cast<double>(working_ask_ct);
            it_orders_per_side_ = orders_per_side;
            it_q_med_fallback_ = (fb_bid || fb2_bid ? 1 : 0) | (fb_ask || fb2_ask ? 2 : 0);
            it_share_bound_ = (sb_bid ? 1 : 0) | (sb_ask ? 2 : 0);
            it_room_bound_ = (rb_bid ? 1 : 0) | (rb_ask ? 2 : 0);
        }

        // I2: the per-view L5 EV and the silent state (margin 0: silent iff EV <= 0, restored at EV > 0).  When the
        // silence lifts with quotes resting (the reducing side's), a full refresh lets the adding side return.
        it_ev_ = iteration::l5_ev_bps(tb, pol.l5_capture_ticks, q_ct);
        l5_silent_ = pol.l5_guard && iteration::l5_silent(it_ev_, pol.l5_margin_bps);
        if (pol.l5_guard && was_silent && !l5_silent_ && !open_orders_.empty()) force_full_refresh_ = true;

        // Owner P1 skew-curve diagnostics: the raw inventory ratio and the curve's value that the target prices read.
        it_inv_ratio_ = position_ratio();
        it_skew_ratio_ = iteration::skew_curve_value(it_inv_ratio_, pol.skew_curve, pol.skew_power,
                                                     pol.skew_knee_frac);
        it_skew_curve_ = pol.skew_curve == iteration::SkewCurve::Convex
                             ? 1
                             : (pol.skew_curve == iteration::SkewCurve::Stepped ? 2 : 0);
        it_skew_power_ = pol.skew_power;
        it_skew_knee_frac_ = pol.skew_knee_frac;
        it_price_ = ref_price;
        // The quote reference this decision read, its displacement off the mid in venue ticks, and the signed depth
        // imbalance behind it. `price` above stays the mid so every recorded `[I1]` field keeps its meaning.
        it_fair_ref_ = fair_price;
        it_fair_shift_ticks_ = config_.quote.tick_size > 0.0 ? (fair_price - ref_price) / config_.quote.tick_size : 0.0;
        it_fair_imb_ = quote_depth_imbalance_;
        it_tick_bps_ = tb;
        it_q_bid_ = q_bid;
        it_q_ask_ = q_ask;
        it_q_ct_ = q_ct;
        it_as5_ = as5;
        it_eas_ = eas;
        it_sigma_short_ = sigma_short;
        it_rv15_ = rv15;
        it_sigma_warm_ = sigma_warm;
        it_rv15_warm_ = rv15_warm;
        it_l0_ct_ = l0_ct > 0.0 ? l0_ct : usd_cap_l0_ct;
        it_leff_ct_ = l_eff_ct;
        it_c0_ct_ = c0_ct;
        it_ceff_ct_ = c_eff_ct;
        it_base_ticks_ = base_ticks;
        it_size_ct_ = upc > 0.0 ? static_cast<double>(eff_clip_) / upc : 0.0;
        maybe_log_iteration(false);
    }

    // One line per decision, on placement or on change or at least once per 60 s of market time while the flags are
    // on; idle unchanged views emit nothing.  The fields and units are the Phase-0 contract with feature-draft.
    void maybe_log_iteration(bool placed)
    {
        const auto& pol = config_.policy;
        if (!pol.any()) return;
        const int silent_flag = l5_silent_ ? 1 : 0;
        const bool cap_changed = pol.usd_cap_k > 0.0 && it_l0_ct_ != it_last_l0_ct_;
        const bool v2_changed = config_.v2_das.armed() &&
                                (v2_bound_mask_ != v2_last_logged_mask_ ||
                                 std::abs(v2_out_.multiplier - v2_last_logged_m_) > 0.02 ||
                                 std::abs(v2_out_.lmax_usd - v2_last_logged_lmax_) > 0.5);
        const bool v2_h2_changed = config_.v2_das.h2 && config_.v2_das.armed() && v2_h2_this_view_ &&
                                   (v2_bound_mask_ != v2_last_logged_mask_ ||
                                    std::abs(v2_h2_state_.lmax_usd - v2_last_logged_lmax_) > 0.5 ||
                                    std::abs(v2_h2_exp_.l0_usd - v2_last_logged_l0_) > 0.5 ||
                                    v2_h2_exp_.clip_bid_ct != v2_last_logged_clip_buy_ ||
                                    v2_h2_exp_.clip_ask_ct != v2_last_logged_clip_ask_ ||
                                    std::abs(v2_h2_state_.target_bid_usd - v2_last_logged_target_bid_) > 0.1 ||
                                    std::abs(v2_h2_state_.target_ask_usd - v2_last_logged_target_ask_) > 0.1);
        const bool changed = it_delta0_ticks_ != it_last_i1_ticks_ || silent_flag != it_last_silent_ ||
                             it_leff_ct_ != it_last_leff_ || it_ceff_ct_ != it_last_ceff_ ||
                             eff_clip_ != it_last_clip_ || eff_clip_buy_ != it_last_clip_buy_ ||
                             eff_clip_sell_ != it_last_clip_sell_ || cap_changed || v2_changed || v2_h2_changed;
        const uint64_t ts = last_view_ts_;
        const bool heartbeat = it_last_log_ts_ == 0 || (ts > 0 && ts >= it_last_log_ts_ + 60000);
        if (!placed && !changed && !heartbeat) return;
        if (placed && it_logged_this_view_) return;
        it_logged_this_view_ = true;
        it_last_log_ts_ = ts;
        it_last_i1_ticks_ = it_delta0_ticks_;
        it_last_silent_ = silent_flag;
        it_last_leff_ = it_leff_ct_;
        it_last_ceff_ = it_ceff_ct_;
        it_last_l0_ct_ = it_l0_ct_;
        it_last_clip_ = eff_clip_;
        it_last_clip_buy_ = eff_clip_buy_;
        it_last_clip_sell_ = eff_clip_sell_;
        const double upc = config_.quote.units_per_contract > 0.0 ? config_.quote.units_per_contract : 1.0;
        const double ct_val = (config_.quote.contract_size > 0.0 ? config_.quote.contract_size : 1.0) *
                              (config_.quote.multiplier > 0.0 ? config_.quote.multiplier : 1.0);
        const double pos_ct = upc > 0.0 ? static_cast<double>(position_) / upc : 0.0;
        if (pol.delta0_spread || pol.target_notional_usd > 0.0 || pol.own_share_cap > 0.0 ||
            pol.skew_curve != iteration::SkewCurve::Linear || config_.risk.linear_skew_off || pol.usd_cap_k > 0.0)
        {
            char cap_suffix[96] = "";
            if (pol.usd_cap_k > 0.0)
                std::snprintf(cap_suffix, sizeof(cap_suffix), " l_max_usd=%.4f L0_ct=%.2f", it_l_max_usd_, it_l0_ct_);
            // --log-fair-ref (log-only, default off): the reference the quote target arithmetic read. `price` is the
            // mid; `fair_ref` is the mid displaced by the selected signal (for depth_noguard, mid + imbalance x 2
            // ticks); `fair_shift_ticks` is (fair_ref - mid)/tick_size in venue ticks; `fair_imb` is the signed depth
            // imbalance (bid-ask)/(bid+ask) over the configured depth levels, or the wall gate's credible one.
            char fair_suffix[128] = "";
            if (config_.signal.log_fair_ref)
                std::snprintf(fair_suffix, sizeof(fair_suffix), " fair_ref=%.6f fair_shift_ticks=%.4f fair_imb=%.6f",
                              it_fair_ref_, it_fair_shift_ticks_, it_fair_imb_);
            std::fprintf(stdout,
                         "[I1] ts=%llu price=%.6f tick_bps=%.4f sigma_short_bps=%.4f sigma_min_bps=%.4f sigma_warm=%d "
                         "q_ct=%.2f q_bid_ct=%.2f q_ask_ct=%.2f as5_q_bps=%.3f e_as_bps=%.3f delta0_bps=%.3f "
                         "delta0_ticks=%d base_spread_ticks=%.2f size_ct=%.2f size_units=%llu notional_usd=%.4f "
                         "target_notional_usd=%.3f fallback=%d own_share_cap=%.6f q_med_window_sec=%.1f "
                         "clip_target_ct=%.2f clip_bid_ct=%.2f clip_ask_ct=%.2f q_med_bid_ct=%.2f q_med_ask_ct=%.2f "
                         "q_med_samples_bid=%d q_med_samples_ask=%d q_med_fallback=%d room_bid_ct=%.2f "
                         "room_ask_ct=%.2f working_bid_ct=%.2f working_ask_ct=%.2f orders_per_side=%llu "
                         "share_bound=%d room_bound=%d inv_ratio=%.4f skew_ratio=%.4f skew_curve=%d skew_power=%.2f "
                         "skew_knee_frac=%.2f%s%s%s\n",
                         static_cast<unsigned long long>(ts), it_price_, it_tick_bps_, it_sigma_short_,
                         it_sigma_short_ * std::sqrt(60.0), it_sigma_warm_ ? 1 : 0, it_q_ct_, it_q_bid_, it_q_ask_,
                         it_as5_, it_eas_, it_delta0_bps_, it_delta0_ticks_, it_base_ticks_, it_size_ct_,
                         static_cast<unsigned long long>(eff_clip_), it_size_ct_ * it_price_ * ct_val,
                         pol.target_notional_usd, (pol.delta0_spread && !it_sigma_warm_) ? 1 : 0, it_own_share_cap_,
                         it_q_med_window_sec_, it_clip_target_ct_, it_clip_bid_ct_, it_clip_ask_ct_, it_q_med_bid_,
                         it_q_med_ask_, it_q_samples_bid_, it_q_samples_ask_, it_q_med_fallback_, it_room_bid_ct_,
                         it_room_ask_ct_, it_working_bid_ct_, it_working_ask_ct_,
                         static_cast<unsigned long long>(it_orders_per_side_), it_share_bound_, it_room_bound_,
                         it_inv_ratio_, it_skew_ratio_, it_skew_curve_, it_skew_power_, it_skew_knee_frac_,
                         config_.risk.linear_skew_off ? " linear_skew_off=1" : "", cap_suffix, fair_suffix);
        }
        if (config_.v2_das.h2 && config_.v2_das.armed())
        {
            // H2: one line per logged decision with raw/robust depth, turnover/m, dimensionless target, raw and
            // rate-limited L_max, exposure-room L0, H2 pre-bound clips/rooms and the bound flags.
            if (v2_h2_this_view_ && v2_h2_state_.valid && v2_h2_exp_.valid)
            {
                const bool h2b = config_.v2_das.h2b;
                const double h2b_target = (h2b && config_.v2_das.target_k > 0.0)
                                              ? v2_h2_exp_.l0_usd / config_.v2_das.target_k
                                              : v2_h2_state_.target_bid_usd;
                std::fprintf(stdout,
                             "[DAS] ts=%llu price=%.6f levels=%llu h2=1 h2b=%d valid=1 bid_usd=%.4f ask_usd=%.4f "
                             "d_bid_raw=%.4f d_ask_raw=%.4f d_bid_rob=%.4f d_ask_rob=%.4f min_usd=%.4f tot_usd=%.4f "
                             "turn_usd=%.4f prints=%llu ratio=%.5f m=%.5f m_eff=%.5f depth_warm=%d tgt_bid_usd=%.4f "
                             "tgt_ask_usd=%.4f lmax_raw_usd=%.4f lmax_usd=%.4f lmax_eff_usd=%.4f target_k=%.3f "
                             "lmax_ct=%.2f l0_ct=%.2f "
                             "l0_usd=%.4f exposure_l0_ct=%.2f exposure_bound=%d rate_bound=%d room_bid_ct=%.2f "
                             "room_ask_ct=%.2f room_bound_bid=%d room_bound_ask=%d clip_bid_ct=%.2f clip_ask_ct=%.2f "
                             "pos_ct=%.2f share_bound=%d room_bound=%d turn_floor=%d turn_cap=%d "
                             "cancel_add_bid=%d cancel_add_ask=%d floor_usd=%.4f roll60_usd=%.4f drop_cap=%d\n",
                             static_cast<unsigned long long>(ts), it_price_,
                             static_cast<unsigned long long>(config_.v2_das.levels), h2b ? 1 : 0,
                             v2_h2_state_.bid_depth_usd,
                             v2_h2_state_.ask_depth_usd, v2_inputs_.bid_depth_usd, v2_inputs_.ask_depth_usd,
                             v2_h2_state_.depth_warm ? v2_inputs_.bid_depth_usd : 0.0,
                             v2_h2_state_.depth_warm ? v2_inputs_.ask_depth_usd : 0.0, v2_h2_state_.min_depth_usd,
                             v2_h2_state_.total_depth_usd, v2_inputs_.turnover_usd,
                             static_cast<unsigned long long>(v2_inputs_.prints), v2_h2_state_.turnover_ratio,
                             v2_h2_state_.multiplier, v2_h2_state_.multiplier,
                             v2_h2_state_.depth_warm ? 1 : 0, h2b_target,
                             h2b_target, v2_h2_state_.lmax_raw_usd, v2_h2_state_.lmax_usd, v2_h2_exp_.l0_usd,
                             config_.v2_das.target_k,
                             static_cast<double>(v2_h2_exp_.lmax_ct), static_cast<double>(v2_h2_exp_.l0_ct),
                             v2_h2_exp_.l0_usd, static_cast<double>(v2_h2_exp_.exposure_l0_ct),
                             v2_h2_exp_.exposure_bound ? 1 : 0, v2_h2_state_.rate_bound ? 1 : 0,
                             static_cast<double>(v2_h2_exp_.room_bid_ct), static_cast<double>(v2_h2_exp_.room_ask_ct),
                             v2_h2_exp_.room_bound_bid ? 1 : 0, v2_h2_exp_.room_bound_ask ? 1 : 0,
                             static_cast<double>(v2_h2_exp_.clip_bid_ct), static_cast<double>(v2_h2_exp_.clip_ask_ct),
                             pos_ct, it_share_bound_, it_room_bound_, v2_h2_state_.turnover_floor ? 1 : 0,
                             v2_h2_state_.turnover_cap ? 1 : 0, v2_h2_cancel_add_bid_ ? 1 : 0,
                             v2_h2_cancel_add_ask_ ? 1 : 0, v2_h2_state_.floor_usd, v2_h2_state_.roll60_usd,
                             v2_h2_state_.drop_cap_applied ? 1 : 0);
            }
            else
            {
                std::fprintf(stdout, "[DAS] ts=%llu price=%.6f levels=%llu h2=1 valid=0\n",
                             static_cast<unsigned long long>(ts), it_price_,
                             static_cast<unsigned long long>(config_.v2_das.levels));
            }
            v2_last_logged_mask_ = v2_bound_mask_;
            v2_last_logged_m_ = v2_h2_state_.multiplier;
            v2_last_logged_lmax_ = v2_h2_state_.lmax_usd;
            v2_last_logged_l0_ = v2_h2_exp_.l0_usd;
            v2_last_logged_clip_buy_ = v2_h2_exp_.clip_bid_ct;
            v2_last_logged_clip_ask_ = v2_h2_exp_.clip_ask_ct;
            v2_last_logged_target_bid_ = v2_h2_state_.target_bid_usd;
            v2_last_logged_target_ask_ = v2_h2_state_.target_ask_usd;
        }
        else if (config_.v2_das.armed())
        {
            // V2 Module 2 LEGACY: one [DAS] line per logged decision with the state the size/cap read (depth,
            // turnover), the continuous outputs (target, L_max), the rounded clips and which bound applied.
            if (v2_out_.valid)
            {
                std::fprintf(stdout,
                             "[DAS] ts=%llu price=%.6f levels=%llu bid_usd=%.4f ask_usd=%.4f min_usd=%.4f tot_usd=%.4f "
                             "turn_usd=%.4f prints=%llu ratio=%.5f m=%.5f tgt_bid_usd=%.4f tgt_ask_usd=%.4f "
                             "lmax_usd=%.4f lmax_ct=%.2f clip_bid_ct=%.2f clip_ask_ct=%.2f pos_ct=%.2f "
                             "room_bid_ct=%.2f room_ask_ct=%.2f share_bound=%d room_bound=%d "
                             "tgt_bid_cap=%d tgt_bid_floor=%d tgt_ask_cap=%d tgt_ask_floor=%d "
                             "lmax_cap=%d lmax_floor=%d turn_floor=%d turn_cap=%d\n",
                             static_cast<unsigned long long>(ts), it_price_,
                             static_cast<unsigned long long>(config_.v2_das.levels), v2_inputs_.bid_depth_usd,
                             v2_inputs_.ask_depth_usd, v2_out_.min_depth_usd, v2_out_.total_depth_usd,
                             v2_inputs_.turnover_usd, static_cast<unsigned long long>(v2_inputs_.prints),
                             v2_out_.turnover_ratio, v2_out_.multiplier, v2_out_.target_bid_usd,
                             v2_out_.target_ask_usd, v2_out_.lmax_usd, static_cast<double>(v2_lmax_ct_),
                             static_cast<double>(v2_clip_buy_units_) / (upc > 0.0 ? upc : 1.0),
                             static_cast<double>(v2_clip_sell_units_) / (upc > 0.0 ? upc : 1.0), pos_ct,
                             it_room_bid_ct_, it_room_ask_ct_, it_share_bound_, it_room_bound_,
                             v2_out_.target_bid_cap ? 1 : 0, v2_out_.target_bid_floor ? 1 : 0,
                             v2_out_.target_ask_cap ? 1 : 0, v2_out_.target_ask_floor ? 1 : 0,
                             v2_out_.lmax_cap ? 1 : 0, v2_out_.lmax_floor ? 1 : 0,
                             v2_out_.turnover_floor ? 1 : 0, v2_out_.turnover_cap ? 1 : 0);
            }
            else
            {
                std::fprintf(stdout, "[DAS] ts=%llu price=%.6f levels=%llu valid=0\n",
                             static_cast<unsigned long long>(ts), it_price_,
                             static_cast<unsigned long long>(config_.v2_das.levels));
            }
            v2_last_logged_mask_ = v2_bound_mask_;
            v2_last_logged_m_ = v2_out_.multiplier;
            v2_last_logged_lmax_ = v2_out_.lmax_usd;
        }
        if (pol.l5_guard)
        {
            int mask = 0;
            if (l5_silent_)
            {
                if (position_ >= 0) mask |= 1;
                if (position_ <= 0) mask |= 2;
            }
            std::fprintf(stdout,
                         "[I2] ts=%llu price=%.6f tick_bps=%.4f q_ct=%.2f as5_q_bps=%.3f e_as_bps=%.3f "
                         "capture_ticks=%.3f capture_bps=%.3f fee_bps=%.1f ev_bps=%.3f margin_bps=%.3f silent=%d "
                         "position_ct=%.2f add_blocked=%d\n",
                         static_cast<unsigned long long>(ts), it_price_, it_tick_bps_, it_q_ct_, it_as5_, it_eas_,
                         pol.l5_capture_ticks, pol.l5_capture_ticks * it_tick_bps_, iteration::kFeeMakerBps, it_ev_,
                         pol.l5_margin_bps, silent_flag, pos_ct, mask);
        }
        if (pol.dyn_budget)
        {
            std::fprintf(stdout,
                         "[I3] ts=%llu price=%.6f rv15=%.4f sigma_short=%.4f sigma_ref=%.4f rv15_warm=%d s=%.4f "
                         "L0_ct=%.2f L_eff_ct=%.2f C0_ct=%.2f C_eff_ct=%.2f clip_ct=%.2f position_ct=%.2f active=%d "
                         "keep_skew=%d inv_frac=%.2f q_over_l0=%.4f\n",
                         static_cast<unsigned long long>(ts), it_price_, it_rv15_, it_sigma_short_,
                         pol.dyn_budget_vol_ref_bps, it_rv15_warm_ ? 1 : 0, it_s_, it_l0_ct_, it_leff_ct_, it_c0_ct_,
                         it_ceff_ct_, it_size_ct_, pos_ct, it_i3_active_ ? 1 : 0, it_keep_skew_ ? 1 : 0,
                         it_inv_frac_, it_q_over_l0_);
        }
        std::fflush(stdout);
    }

    L2MarketMakerBaseConfig config_;
    // V2 Module 2 generic DAS state (all inert when no --v2-das-* arm is named).
    std::deque<std::pair<uint64_t, double>> v2_trades_; // (ts, natural USD notional) in the rolling window
    double v2_trade_sum_usd_{0.0};
    bool v2_depth_valid_{false};
    bool v2_das_this_view_{false};
    v2_das::Inputs v2_inputs_{};
    v2_das::Outputs v2_out_{};
    uint32_t v2_bound_mask_{0};
    uint32_t v2_last_logged_mask_{0};
    double v2_last_logged_m_{1.0};
    double v2_last_logged_lmax_{0.0};
    int64_t v2_lmax_ct_{0};
    uint64_t v2_clip_buy_units_{0};
    uint64_t v2_clip_sell_units_{0};
    // H2 (risk/exposure normalizer) state: trailing depth samples, robust/rate-limited state, exposure-room clips.
    std::deque<std::tuple<uint64_t, double, double>> v2_depth_samples_;
    v2_das::H2StateOutputs v2_h2_state_{};
    v2_das::H2ExposureOutputs v2_h2_exp_{};
    uint64_t v2_h2_last_ts_{0};
    double v2_h2_prev_lmax_usd_{0.0};
    std::deque<std::pair<uint64_t, double>> v2_h2_lmax_hist_;
    bool v2_h2_this_view_{false};
    bool v2_h2_cancel_add_bid_{false};
    bool v2_h2_cancel_add_ask_{false};
    int64_t v2_l0_ct_{0};
    double v2_l0_usd_{0.0};
    double v2_last_logged_l0_{0.0};
    int64_t v2_last_logged_clip_buy_{0};
    int64_t v2_last_logged_clip_ask_{0};
    double v2_last_logged_target_bid_{0.0};
    double v2_last_logged_target_ask_{0.0};
    // The shadow state the default-off I1/I2/I3 policy reads (null when no policy flag is on).
    const ShadowState* shadow_{nullptr};
    // The effective limits of the last view: equal to the configured values while the policy is off.
    int64_t eff_limit_{0};
    int64_t eff_comfort_{0};
    uint64_t eff_clip_{0};
    // Owner P0 own-share per-side clips (equal to eff_clip_ when the flag is off); eff_clip_ is max(buy, sell).
    uint64_t eff_clip_buy_{0};
    uint64_t eff_clip_sell_{0};
    bool dyn_active_{false};
    double policy_half_width_{0.0};
    bool l5_silent_{false};
    // The last policy decision, kept for the `[I1]/[I2]/[I3]` log lines.
    double it_price_{0.0};
    // The quote reference of the last view (`--log-fair-ref`): the `fair_price` the target arithmetic read, its
    // displacement off the mid in venue ticks, and the signed depth imbalance that produced the depth term.
    double it_fair_ref_{0.0};
    double it_fair_shift_ticks_{0.0};
    double it_fair_imb_{0.0};
    double it_tick_bps_{0.0};
    double it_q_bid_{0.0};
    double it_q_ask_{0.0};
    double it_q_ct_{0.0};
    double it_as5_{0.0};
    double it_eas_{0.0};
    double it_delta0_bps_{0.0};
    int it_delta0_ticks_{0};
    double it_base_ticks_{0.0};
    double it_size_ct_{0.0};
    double it_sigma_short_{0.0};
    double it_rv15_{0.0};
    bool it_sigma_warm_{false};
    bool it_rv15_warm_{false};
    double it_s_{1.0};
    double it_l0_ct_{0.0};
    // Chain 1 USD cap (replay-only): L_max,USD = K*N0, logged in [I1] as `l_max_usd` when --usd-cap-k is on.
    double it_l_max_usd_{0.0};
    double it_leff_ct_{0.0};
    double it_c0_ct_{0.0};
    double it_ceff_ct_{0.0};
    double it_ev_{0.0};
    // Owner P1 (merged rule) diagnostics, logged in [I1]: the target clip, the per-side clips, the rolling median
    // queues, the room and which constraint bound each side.
    bool it_p1_on_{false};
    double it_own_share_cap_{0.0};
    double it_q_med_window_sec_{60.0};
    double it_clip_target_ct_{0.0};
    double it_clip_bid_ct_{0.0};
    double it_clip_ask_ct_{0.0};
    double it_q_med_bid_{0.0};
    double it_q_med_ask_{0.0};
    int it_q_samples_bid_{0};
    int it_q_samples_ask_{0};
    int it_q_med_fallback_{0};
    double it_room_bid_ct_{-1.0};
    double it_room_ask_ct_{-1.0};
    // The same-side working/pending quantity (contracts) the room lock nets out: every order in the working set on
    // that side, from submit (before the ack) through its terminal report, reduced by partial fills.
    double it_working_bid_ct_{0.0};
    double it_working_ask_ct_{0.0};
    uint64_t it_orders_per_side_{1};
    // Owner P1 skew-curve diagnostics, logged in [I1]: the raw inventory ratio u and the curve's value f(u).
    double it_inv_ratio_{0.0};
    double it_skew_ratio_{0.0};
    int it_skew_curve_{0};
    double it_skew_power_{2.0};
    double it_skew_knee_frac_{0.5};
    int it_share_bound_{0};
    int it_room_bound_{0};
    // Per-side queue samples for the rolling median: (ts_ms, q contracts) at the side's candidate quote price.
    std::deque<std::pair<int64_t, double>> q_samples_bid_;
    std::deque<std::pair<int64_t, double>> q_samples_ask_;
    bool size_mode_active_{false};
    // Line-C (I3 condition arms) diagnostics, logged in [I3].
    bool it_i3_active_{true};
    bool it_keep_skew_{false};
    double it_inv_frac_{0.0};
    double it_q_over_l0_{0.0};
    uint64_t it_last_log_ts_{0};
    int it_last_i1_ticks_{-1};
    int it_last_silent_{-1};
    double it_last_leff_{-1.0};
    double it_last_ceff_{-1.0};
    double it_last_l0_ct_{-1.0};
    uint64_t it_last_clip_{0};
    uint64_t it_last_clip_buy_{0};
    uint64_t it_last_clip_sell_{0};
    bool it_logged_this_view_{false};
    std::unordered_map<uint64_t, StrategyOrder> open_orders_;
    // What each working order was sent for, because `open_orders_` holds what is *left* and a venue recomputes the
    // remainder from the total: an amend built from the remaining quantity is declined once anything has filled.
    std::unordered_map<uint64_t, uint64_t> order_totals_;
    // The working orders whose cancel this strategy has already asked for. The pipeline's ledger counts one request
    // per order rather than one per cycle, and this keeps the strategy's own count and loop to the same rule.
    std::unordered_set<uint64_t> cancel_requested_;
    // Amends this view asked for, consumed by the pipeline on the same cycle as the cancels.
    std::vector<AmendRequest> amend_requests_;
    SubmittedOrders submitted_orders_;
    std::deque<TradeVolume> recent_trades_;
    // The decay-weighted same-side taker intensity (the Hawkes arm): the two sides' exponentially decayed quantity,
    // and the clock the decay is measured from.
    double buy_intensity_{0.0};
    double sell_intensity_{0.0};
    uint64_t intensity_ts_{0};
    // The conditional arm's witnesses: the mid about a second ago and the clock it was sampled at.
    double mid_1s_ago_{0.0};
    uint64_t mid_1s_ts_{0};
    // The hold arm's state: the side being pulled, whether the hold is live, and when it expires.
    Side hawkes_pull_side_{Side::Buy};
    bool hawkes_pull_active_{false};
    uint64_t hawkes_pull_until_{0};
    // The crossing edge: the pull fires when the flow's share rises above the ratio, not on every view it stays above
    // (the recorded arm held the side off for 87 % of the clock because the share never fell back).
    bool hawkes_was_above_sell_{false};
    bool hawkes_was_above_buy_{false};
    uint64_t buy_volume_{0};
    uint64_t sell_volume_{0};
    // Phase 5a: the regime the session resolved for this minute (the schedule's row), and the public entry that
    // applies it. The engine's own risk rules keep running inside every mode.
    RegimeMode regime_{RegimeMode::Active};
    int64_t position_{0};
    // The carried position's volume-weighted entry and the mid of the last view: together they answer "is this tail marked
    // against us", which is the condition the conditional wind-down reads (`open_pnl_bps`).
    double average_entry_{0.0};
    // The mid at the fill that opened (or crossed into) the carried episode; the exit-size rule's displacement base.
    double episode_start_mid_{0.0};
    // The view timestamp at which the position last crossed zero: the hold-timer's age clock.
    uint64_t position_opened_ts_{0};
    // The flatten band's in-flight guard: one reduce-only order at a time (see the flatten branch).
    bool flatten_pending_{false};
    // The aging taker phase's latch (--aging-taker-s): once the position has reached T3 without a reduction the phase
    // stays on and slices follow one after another until flat (a slice is itself a reduction and would otherwise reset
    // the aging clock); a flat position or a sign flip clears it.
    bool aging_taker_active_{false};
    // M3 state-conditional exit: the market state history, the latch and the entry timestamp (protocol §5).
    std::deque<std::pair<uint64_t, double>> state_taker_mid_hist_;
    bool state_taker_latched_{false};
    uint64_t state_taker_entry_ts_{0};
    bool state_taker_state_active_{false};
    uint64_t flatten_order_id_{0};
    double last_view_mid_{0.0};
    // The single-sided pause state per side: once the flow pauses the against-flow side, it stays paused until the
    // flow relaxes below the exit threshold, so a flow hovering at the band edge does not churn the side.
    bool ask_single_sided_{false};
    bool bid_single_sided_{false};
    bool cancel_pending_{false};
    // The safe-side re-price one-shot request (honoured by needs_refresh).
    bool force_full_refresh_{false};
    // P1-1a closing-side give latch: active on |position| >= on until below off; `close_give_side_` is the closing
    // side of the latched position (Sell for long, Buy for short). `close_give_reprice_` is the narrow side-only
    // reprice handoff: the closing side was pulled (or is absent) and is to be placed at its new target alone while
    // the adding side's resting quote is left working -- no full refresh and no adding-side churn.
    bool close_give_active_{false};
    Side close_give_side_{Side::Unknown};
    bool close_give_reprice_{false};
    Side close_give_reprice_side_{Side::Unknown};
    // P1-1b cancel-in-flight-adds latch: active on |position| >= on until below off; `cancel_adds_side_` is the
    // adding side to cancel and silence (Buy for long, Sell for short).
    bool cancel_adds_active_{false};
    Side cancel_adds_side_{Side::Unknown};
    // Reporting counters for the two latches (printed only when the corresponding flag is on).
    uint64_t close_give_events_{0};
    uint64_t close_give_views_{0};
    uint64_t cancel_adds_events_{0};
    uint64_t cancel_adds_views_{0};
    uint64_t cancel_adds_orders_{0};
    // The loss latch's reduce-only state (see apply_kill_mode): its mode, the arming view and the last reducing fill.
    KillMode kill_mode_{KillMode::None};
    uint64_t kill_ts_{0};
    uint64_t last_reduce_ts_{0};
    // NES native Phase 0 state: activity/turnover trade ring (ts, notional proxy), activity aging clock and ∫u dt budget.
    // fix/activity-clock-perf: the rate used to scan the whole 900 s ring twice per view; on 11-22 (1.67M views, avg
    // 28.3k trades in the window, max 94k) that is ~95e9 double scans.  The ring is a flat vector (arrival order) and
    // the age buckets are pointer ranges into it; see activity_rate_at for the exact (bit-identical) rate recovery.
    std::vector<std::pair<uint64_t, double>> activity_trades_;
    std::size_t activity_head_{0};          // first not-pruned trade index (old deque front)
    bool activity_ordered_{true};           // trades arrive in nondecreasing ts (the old bucket mapping expects it)
    std::size_t activity_arrived_{0};       // trades already folded into the incremental state
    bool activity_incremental_{false};
    std::vector<std::size_t> activity_bucket_first_;  // bucket j = [first[j], first[j+1]) (last to total)
    std::vector<long double> activity_bucket_approx_;  // running sum of each bucket (long double)
    std::vector<long double> activity_bucket_abs_;     // sum of |v| ever added, for the ordering error bound
    std::size_t activity_short_first_{0};   // short window = [short_first, total)
    double activity_short_sum_{0.0};        // naive sum over the short window, cached between pops
    double aging_activity_s_{0.0};
    uint64_t aging_activity_ts_{0};
    uint64_t aging_activity_anchor_{0};
    double budget_b_{0.0};
    uint64_t budget_ts_{0};
    uint64_t budget_anchor_{0};
    // The directional pull's two flags: one per side, so a bid freeze does not pull the ask.
    bool cancel_side_pending_bid_{false};
    bool cancel_side_pending_ask_{false};
    uint64_t quote_age_{0};
    // The current view's signed depth imbalance (the depth term's own input), set by quote_view for the I1 log.
    double quote_depth_imbalance_{0.0};
    double last_fair_price_{0.0};
    double last_market_mid_{0.0};
    uint64_t queue_activity_{0};
    uint64_t queue_hold_count_{0};
    // The view clock and the last time the fair price moved, which is what the asymmetric refresh measures.
    uint64_t last_view_ts_{0};
    uint64_t fair_change_ts_{0};
    // The B2 dwell state: the first view of the current strictly-above-threshold spell, and whether the dwell has
    // elapsed (see update_high_price_short_cap_state).
    uint64_t high_price_above_ts_{0};
    bool high_price_short_cap_ready_{false};
    // What the last requote actually sent per side, so the next one can tell chasing from retreating.
    double last_placed_bid_{0.0};
    double last_placed_ask_{0.0};
    StrategyMetrics metrics_;
    MarkoutEstimate markout_estimate_;

   public:
    // How often the decision layer refused to quote, so a run can report what it declined to do rather than only
    // what it did. Exposed through accessors because the counters themselves live in the configuration.
    [[nodiscard]] uint64_t edge_gate_skips() const { return config_.counters.edge_gate_skips; }
    [[nodiscard]] uint64_t min_spread_skips() const { return config_.counters.min_spread_skips; }
    [[nodiscard]] uint64_t max_spread_skips() const override { return config_.counters.max_spread_skips; }
    [[nodiscard]] uint64_t advance_skips() const { return config_.counters.advance_skips; }
    [[nodiscard]] uint64_t markout_gate_skips() const override { return config_.counters.markout_gate_skips; }
    [[nodiscard]] uint64_t depth_capped_rungs() const { return config_.counters.depth_capped_rungs; }
    [[nodiscard]] uint64_t depth_unquoted_quantity() const { return config_.counters.depth_unquoted_quantity; }
    [[nodiscard]] uint64_t flatten_orders() const override { return config_.counters.flatten_orders; }
    [[nodiscard]] uint64_t flatten_quantity() const override { return config_.counters.flatten_quantity; }
};
