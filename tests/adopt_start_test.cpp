// Phase 3 (stateless Exchange-SSOT start): the adopted-start sequence, its bound arithmetic, the ledger/strategy
// seeding and the adopted-drain clamp. Everything runs against a scripted in-process transport -- no socket, no venue,
// no market data -- so the failure modes (old relay, pending not draining, unstable q, unknown position/equity, late
// fill, two instruments on one account) are pinned deterministically rather than waited for.
//
// What it pins:
//   * the bound arithmetic: L0_ct(P) for a USD-cap seat, the row/inventory cap for K=0, |q_ct|*P*ctVal <= cap, exact
//     equality, the grid, the units convention, unbounded refusal, over-bound refuse vs drain;
//   * the sequence: capability probe before any cancel, instrument-scoped cancels only, pending 0, two stable q reads
//     with a pending re-check after each, opening equity, bound, adoption values; never account-wide PENDING/cancel;
//   * the seeding: opening equity at adoption, position at the adoption mark with entry_fees = 0, one closing fill
//     realising (P2-P)*q, and the strategy's avg/entry_ts/episode_mid/aging seeded at adoption;
//   * adopted drain: closing side only through the Phase 1 clamp, never a flip, silent at flat.

#include <algorithm>
#include <cassert>
#include <fstream>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "accounting/portfolio.h"
#include "app/live_venue_driver.h"
#include "app/pipeline.h"
#include "common/instrument_spec.h"
#include "exchange/matching_engine.h"
#include "support/test_support.h"
#include "common/market_event.h"
#include "lines/live_venue.h"
#include "orderbook/top_of_book.h"
#include "strategy/maker/l2_market_maker_base.h"

namespace
{
// The strategy's carried-position clocks and marks are protected state; a test subclass re-exposes them without
// widening the production interface.
class InspectableStrategy : public L2MarketMakerBase
{
  public:
    using L2MarketMakerBase::L2MarketMakerBase;
    using L2MarketMakerBase::aging_age_seconds;
    using L2MarketMakerBase::episode_adverse_ticks;
    using L2MarketMakerBase::hold_age_seconds;
    using L2MarketMakerBase::open_pnl_bps;
};

// A venue with scripted state: answers the adopted start's queries, removes cancelled ids (unless told to ignore the
// cancel), and records every frame. It answers synchronously inside `send`, so a `LiveVenue` with a positive query
// timeout sees the generation move on its first poll and no test waits on a clock.
class ScriptedVenue : public IVenueTransport
{
  public:
    LiveVenue* venue{nullptr};
    std::vector<std::string> frames;
    std::vector<uint64_t> pending_this;
    std::vector<uint64_t> pending_other;
    std::map<uint64_t, int> cancel_ignores;
    std::vector<std::pair<int64_t, double>> position_reads;
    std::size_t position_read_index{0};
    int64_t default_units{0};
    double default_mark{0.0413};
    double default_avg{0.0};
    int64_t units_per_coin{1000000};
    std::string coin{"UP"};
    double equity{1000.0};
    bool old_relay{false};
    bool pending_unavailable{false};
    bool pending_unavailable_after_probe{false};
    bool position_unavailable{false};
    int position_fail_call{-1};
    bool equity_unavailable{false};
    int pending_appears_after_read{-1};
    uint64_t pending_appears_id{90};
    int pending_inst_calls{0};
    int position_full_calls{0};
    int equity_calls{0};
    int account_pending_calls{0};
    int cancel_frames{0};
    int other_seat_cancel_frames{0};

    bool send(std::string_view frame) override
    {
        const std::string text(frame);
        frames.push_back(text);
        if (venue == nullptr) return true;
        if (text == "PENDING")
        {
            // The adopted sequence must never ask the account-wide list: its ids are another seat's orders to cancel.
            ++account_pending_calls;
            venue->on_frame("PENDING 0");
            return true;
        }
        if (text == "PENDING_INST")
        {
            ++pending_inst_calls;
            if (old_relay)
            {
                // An old relay answers a non-order frame with a REJECT for an id it does not hold, and nothing that
                // could be read as a PENDING_INST answer.
                venue->on_frame("REJECT 0 relay");
                return true;
            }
            if (pending_unavailable || (pending_unavailable_after_probe && pending_inst_calls > 1))
            {
                venue->on_frame("PENDING_INST unavailable");
                return true;
            }
            std::ostringstream answer;
            answer << "PENDING_INST " << pending_this.size();
            for (const uint64_t id : pending_this) answer << ' ' << id;
            venue->on_frame(answer.str());
            return true;
        }
        if (text == "POSITION_FULL")
        {
            ++position_full_calls;
            if (position_unavailable || (position_fail_call > 0 && position_full_calls == position_fail_call))
            {
                venue->on_frame("POSITION_FULL unavailable");
                return true;
            }
            int64_t units = default_units;
            double mark = default_mark;
            if (position_read_index < position_reads.size())
            {
                units = position_reads[position_read_index].first;
                mark = position_reads[position_read_index].second;
            }
            ++position_read_index;
            std::ostringstream answer;
            answer << "POSITION_FULL " << units << ' ' << units_per_coin << ' ' << coin << ' ' << mark << ' '
                   << default_avg;
            venue->on_frame(answer.str());
            if (pending_appears_after_read == position_full_calls)
                pending_this.push_back(pending_appears_id);
            return true;
        }
        if (text == "EQUITY")
        {
            ++equity_calls;
            if (equity_unavailable)
            {
                venue->on_frame("EQUITY unavailable");
                return true;
            }
            std::ostringstream answer;
            answer << "EQUITY " << equity;
            venue->on_frame(answer.str());
            return true;
        }
        if (text.rfind("CANCEL ", 0) == 0)
        {
            ++cancel_frames;
            const uint64_t id = std::stoull(text.substr(7));
            if (std::find(pending_other.begin(), pending_other.end(), id) != pending_other.end())
                ++other_seat_cancel_frames;
            auto ignored = cancel_ignores.find(id);
            if (ignored != cancel_ignores.end() && ignored->second > 0)
            {
                --ignored->second;
                return true;
            }
            pending_this.erase(std::remove(pending_this.begin(), pending_this.end(), id), pending_this.end());
            return true;
        }
        // ORDER/CLOSE/anything else is recorded and asserted absent by the adoption cases: adoption never places an
        // order and never flattens.
        return true;
    }
};

struct Harness
{
    ScriptedVenue wire;
    LiveVenue venue;
    explicit Harness(uint64_t query_timeout_ms = 5)
        : venue(wire, LiveVenueConfig{.query_timeout_ms = query_timeout_ms})
    {
        wire.venue = &venue;
    }
};

AdoptBoundInputs up_bound()
{
    // A UP-like USD-cap seat: contract_size 10 UP per contract, quantity_scale 1e6, K=12, N0=4.30, exposure cap 77.4.
    AdoptBoundInputs bound;
    bound.usd_cap_k = 12.0;
    bound.target_notional_usd = 4.30;
    bound.inventory_limit_units = 500000000;
    bound.max_exposure_usd = 77.4;
    bound.quantity_scale = 1000000;
    bound.contract_size = 10.0;
    bound.multiplier = 1.0;
    bound.symbol = "UP-USDT-SWAP";
    bound.coin = "UP";
    bound.adopt_over_cap = "refuse";
    return bound;
}

AdoptTiming fast_timing()
{
    return AdoptTiming{.cancel_rounds = 5,
                       .cancel_settle_ms = 0,
                       .no_progress_limit = 2,
                       .sequence_attempts = 3,
                       .q_settle_ms = 0,
                       .equity_attempts = 2,
                       .equity_retry_ms = 0};
}

bool has_frame(const ScriptedVenue& wire, const std::string& frame)
{
    return std::find(wire.frames.begin(), wire.frames.end(), frame) != wire.frames.end();
}

bool any_frame_starts_with(const ScriptedVenue& wire, const std::string& prefix)
{
    for (const std::string& frame : wire.frames)
        if (frame.rfind(prefix, 0) == 0) return true;
    return false;
}

void expect_adopted(const AdoptStartResult& result, int64_t units)
{
    assert(!result.refused);
    assert(result.reason.empty());
    assert(result.q_units == units);
    assert(result.pending_at_start == 0);
    assert(result.opening_equity_usd > 0.0);
    assert(result.mark_px > 0.0);
}

// ---------------------------------------------------------------------------------------------------------------------
// 1. Bound arithmetic, pure.
// ---------------------------------------------------------------------------------------------------------------------
void test_bound_arithmetic()
{
    const AdoptBoundInputs bound = up_bound();
    // A 2-contract long inside every bound: q=20,000,000 units = 2 contracts; L0_ct(0.0413) = floor(51.6/0.413) = 124;
    // exposure = 2 * 0.0413 * 10 = 0.826 USD <= 77.4.
    {
        const AdoptBoundResult out = evaluate_adopt_bound(20000000, 1000000, "UP", 0.0413, bound);
        assert(out.evaluated && !out.refused && !out.over_bound);
        assert(out.q_contracts == 2);
        assert(out.units_per_contract == 10000000);
        assert(out.l_max_ct == 124);
        assert(std::abs(out.exposure_usd - 0.826) < 1e-12);
        assert(std::abs(out.cap_usd - 77.4) < 1e-12);
        assert(!out.drain);
    }
    // A short is bounded by |q|, and its exposure is positive.
    {
        const AdoptBoundResult out = evaluate_adopt_bound(-20000000, 1000000, "UP", 0.0413, bound);
        assert(!out.refused && !out.over_bound);
        assert(out.q_contracts == -2);
        assert(std::abs(out.exposure_usd - 0.826) < 1e-12);
    }
    // Boundary: q_ct == L_max_ct passes (exactly 124 contracts); one more contract is over the cap.
    {
        const AdoptBoundResult at = evaluate_adopt_bound(124 * 10000000LL, 1000000, "UP", 0.0413, bound);
        assert(!at.refused && !at.over_cap && !at.over_bound);
        assert(at.l_max_ct == 124);
        const AdoptBoundResult over = evaluate_adopt_bound(125 * 10000000LL, 1000000, "UP", 0.0413, bound);
        assert(!over.refused && over.over_cap && over.over_bound);
        assert(over.l_max_ct == 124);
    }
    // Exposure equality passes; one tick above the cap fails even inside L_max.
    {
        AdoptBoundInputs capped = bound;
        capped.usd_cap_k = 0.0;
        capped.inventory_limit_units = 500 * 10000000LL;  // 500 contracts
        const double cap = 30.0 * 0.0413 * 10.0;
        capped.max_exposure_usd = cap;
        const AdoptBoundResult at = evaluate_adopt_bound(30 * 10000000LL, 1000000, "UP", 0.0413, capped);
        assert(!at.refused && !at.over_exposure && !at.over_bound);
        capped.max_exposure_usd = cap - 1e-6;
        const AdoptBoundResult over = evaluate_adopt_bound(30 * 10000000LL, 1000000, "UP", 0.0413, capped);
        assert(!over.refused && over.over_exposure && !over.over_cap && over.over_bound);
    }
    // K=0 uses the row/inventory cap in contracts; a non-integral cap is refused rather than floored.
    {
        AdoptBoundInputs row = bound;
        row.usd_cap_k = 0.0;
        row.inventory_limit_units = 50 * 10000000LL;
        row.max_exposure_usd = 0.0;
        const AdoptBoundResult at = evaluate_adopt_bound(50 * 10000000LL, 1000000, "UP", 0.0413, row);
        assert(!at.refused && !at.over_cap && at.l_max_ct == 50);
        const AdoptBoundResult over = evaluate_adopt_bound(51 * 10000000LL, 1000000, "UP", 0.0413, row);
        assert(!over.refused && over.over_cap && over.over_bound);
        row.inventory_limit_units = 50 * 10000000LL + 1;
        const AdoptBoundResult off_grid = evaluate_adopt_bound(0, 1000000, "UP", 0.0413, row);
        assert(off_grid.refused && off_grid.reason == "inventory-cap-off-grid");
    }
    // The units convention must be this engine's: a different units-per-coin or another coin is refused, and an
    // unreadable mark is refused (never read as zero).
    {
        const AdoptBoundResult mismatch = evaluate_adopt_bound(20000000, 2000000, "UP", 0.0413, bound);
        assert(mismatch.refused && mismatch.reason == "position-units-mismatch");
        const AdoptBoundResult coin = evaluate_adopt_bound(20000000, 1000000, "BTC", 0.0413, bound);
        assert(coin.refused && coin.reason == "position-units-mismatch");
        const AdoptBoundResult no_mark = evaluate_adopt_bound(20000000, 1000000, "UP", 0.0, bound);
        assert(no_mark.refused && no_mark.reason == "position-mark-unknown");
    }
    // A quantity off the contract grid is refused (OKX net positions are whole contracts).
    {
        const AdoptBoundResult off = evaluate_adopt_bound(20000001, 1000000, "UP", 0.0413, bound);
        assert(off.refused && off.reason == "position-off-grid");
    }
    // No configured bound at all is refused (fail-closed): a position nothing can see is not adopted.
    {
        AdoptBoundInputs none = bound;
        none.usd_cap_k = 0.0;
        none.inventory_limit_units = 0;
        none.max_exposure_usd = 0.0;
        const AdoptBoundResult out = evaluate_adopt_bound(20000000, 1000000, "UP", 0.0413, none);
        assert(out.refused && out.reason == "position-unbounded");
    }
    // Over-bound reports the state; it does not decide: `drain` marks the intent, `refuse` leaves it for the sequence.
    {
        AdoptBoundInputs drain = bound;
        drain.adopt_over_cap = "drain";
        const AdoptBoundResult out = evaluate_adopt_bound(200 * 10000000LL, 1000000, "UP", 0.0413, drain);
        assert(!out.refused && out.over_bound && out.drain);
        const AdoptBoundResult refuse = evaluate_adopt_bound(200 * 10000000LL, 1000000, "UP", 0.0413, bound);
        assert(!refuse.refused && refuse.over_bound && !refuse.drain);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// 2. The sequence: capability probe, cancels, stable q, equity, bound, adoption values.
// ---------------------------------------------------------------------------------------------------------------------
void test_adopt_flat()
{
    Harness h;
    h.wire.default_units = 0;
    h.wire.default_mark = 0.0413;
    h.wire.equity = 1000.0;
    const AdoptStartResult result = run_adopt_start(h.venue, up_bound(), fast_timing());
    expect_adopted(result, 0);
    assert(result.q_contracts == 0);
    assert(result.l_max_ct == 124);
    assert(result.exposure_usd == 0.0);
    assert(result.cancels_sent == 0);
    assert(!result.drain);
    // The probe is first and read-only; a flat adoption still runs it and the pending check.
    assert(h.wire.frames.front() == "PENDING_INST");
    assert(h.wire.frames.back() == "PENDING_INST");  // the final pending re-check after the equity read
    assert(h.wire.account_pending_calls == 0);
    assert(h.wire.cancel_frames == 0);
    assert(h.wire.pending_inst_calls >= 5);
    assert(h.wire.position_full_calls == 2);
    assert(h.wire.equity_calls == 1);
}

void test_adopt_long_pending_two_to_zero()
{
    Harness h;
    h.wire.pending_this = {11, 12};
    h.wire.position_reads = {{20000000, 0.0413}, {20000000, 0.0413}};
    h.wire.equity = 1000.0;
    const AdoptStartResult result = run_adopt_start(h.venue, up_bound(), fast_timing());
    expect_adopted(result, 20000000);
    assert(result.q_contracts == 2);
    assert(result.cancels_sent == 2);
    assert(result.l_max_ct == 124);
    assert(std::abs(result.exposure_usd - 0.826) < 1e-12);
    assert(std::abs(result.opening_equity_usd - 1000.0) < 1e-12);
    assert(h.wire.pending_this.empty());
    assert(has_frame(h.wire, "CANCEL 11") && has_frame(h.wire, "CANCEL 12"));
    assert(h.wire.cancel_frames == 2);
    // Never account-wide: no `PENDING`, no order, no close.
    assert(h.wire.account_pending_calls == 0);
    assert(!any_frame_starts_with(h.wire, "ORDER"));
    assert(!any_frame_starts_with(h.wire, "CLOSE"));
    // The probe happened before the first cancel.
    const auto first_cancel = std::find(h.wire.frames.begin(), h.wire.frames.end(), "CANCEL 11");
    const auto probe = std::find(h.wire.frames.begin(), h.wire.frames.end(), "PENDING_INST");
    assert(probe < first_cancel);
}

void test_adopt_short()
{
    Harness h;
    h.wire.default_units = -20000000;
    h.wire.position_reads = {{-20000000, 0.0413}, {-20000000, 0.0413}};
    h.wire.equity = 1000.0;
    const AdoptStartResult result = run_adopt_start(h.venue, up_bound(), fast_timing());
    expect_adopted(result, -20000000);
    assert(result.q_contracts == -2);
    assert(std::abs(result.exposure_usd - 0.826) < 1e-12);
}

void test_old_relay_refused_before_cancel()
{
    Harness h;
    h.wire.old_relay = true;
    h.wire.pending_this = {11, 12};
    const AdoptStartResult result = run_adopt_start(h.venue, up_bound(), fast_timing());
    assert(result.refused && result.reason == "relay-lacks-pending-inst");
    // The capability probe precedes every cancel: an old relay gets no cancel at all.
    assert(h.wire.cancel_frames == 0);
    assert(h.wire.frames.size() == 1 && h.wire.frames[0] == "PENDING_INST");
    assert(h.wire.position_full_calls == 0 && h.wire.equity_calls == 0);
}

void test_pending_unavailable()
{
    // Unavailable at the probe: refuse before any cancel.
    {
        Harness h;
        h.wire.pending_unavailable = true;
        const AdoptStartResult result = run_adopt_start(h.venue, up_bound(), fast_timing());
        assert(result.refused && result.reason == "relay-lacks-pending-inst");
        assert(h.wire.cancel_frames == 0);
        assert(h.wire.frames.size() == 1);
    }
    // Probe answers, then the cancel loop's read is unavailable: refuse, no cancel.
    {
        Harness h;
        h.wire.pending_unavailable_after_probe = true;
        h.wire.pending_this = {11};
        const AdoptStartResult result = run_adopt_start(h.venue, up_bound(), fast_timing());
        assert(result.refused && result.reason == "pending-inst-unavailable");
        assert(h.wire.cancel_frames == 0);
        assert(h.wire.position_full_calls == 0);
    }
}

void test_pending_not_draining()
{
    // One cancel is ignored: the set shrinks 2 -> 1, then makes no progress twice and the loop refuses, naming the id.
    {
        Harness h;
        h.wire.pending_this = {11, 12};
        h.wire.cancel_ignores[12] = 100;
        const AdoptStartResult result = run_adopt_start(h.venue, up_bound(), fast_timing());
        assert(result.refused && result.reason == "pending-not-draining");
        assert((result.remaining_ids == std::vector<uint64_t>{12}));
        assert(h.wire.position_full_calls == 0 && h.wire.equity_calls == 0);
        assert(h.wire.cancel_frames == 4);
    }
    // Every cancel is ignored: refuse with both ids after the bounded rounds, and never read a position.
    {
        Harness h;
        h.wire.pending_this = {11, 12};
        h.wire.cancel_ignores[11] = 100;
        h.wire.cancel_ignores[12] = 100;
        const AdoptStartResult result = run_adopt_start(h.venue, up_bound(), fast_timing());
        assert(result.refused && result.reason == "pending-not-draining");
        assert((result.remaining_ids == std::vector<uint64_t>{11, 12}));
        assert(h.wire.position_full_calls == 0 && h.wire.equity_calls == 0);
    }
    // A cancel that fills before the cancel lands removes the id from pending: the loop drains and adopts.
    {
        Harness h;
        h.wire.pending_this = {11, 12};
        h.wire.position_reads = {{20000000, 0.0413}, {20000000, 0.0413}};
        h.wire.pending_appears_after_read = -1;
        const AdoptStartResult result = run_adopt_start(h.venue, up_bound(), fast_timing());
        expect_adopted(result, 20000000);
    }
}

void test_position_and_equity_unknowns()
{
    // Unknown position: never zero, refused before any equity read or adoption.
    {
        Harness h;
        h.wire.position_unavailable = true;
        const AdoptStartResult result = run_adopt_start(h.venue, up_bound(), fast_timing());
        assert(result.refused && result.reason == "position-unknown");
        assert(h.wire.equity_calls == 0);
    }
    // The second q read is unavailable: the sequence refuses rather than treating a lost answer as stable.
    {
        Harness h;
        h.wire.position_fail_call = 2;
        const AdoptStartResult result = run_adopt_start(h.venue, up_bound(), fast_timing());
        assert(result.refused && result.reason == "position-unknown");
        assert(h.wire.equity_calls == 0);
    }
    // Unknown equity: the position was read, the opening basis was not; refuse.
    {
        Harness h;
        h.wire.position_reads = {{20000000, 0.0413}, {20000000, 0.0413}};
        h.wire.equity_unavailable = true;
        const AdoptStartResult result = run_adopt_start(h.venue, up_bound(), fast_timing());
        assert(result.refused && result.reason == "equity-unknown");
        assert(h.wire.equity_calls == 2);  // the bounded attempts were spent
    }
    // A non-positive equity is not a balance to open on.
    {
        Harness h;
        h.wire.position_reads = {{20000000, 0.0413}, {20000000, 0.0413}};
        h.wire.equity = 0.0;
        const AdoptStartResult result = run_adopt_start(h.venue, up_bound(), fast_timing());
        assert(result.refused && result.reason == "equity-unknown");
    }
    // Units convention mismatch and off-grid quantity refuse before any equity read.
    {
        Harness h;
        h.wire.units_per_coin = 2000000;
        const AdoptStartResult result = run_adopt_start(h.venue, up_bound(), fast_timing());
        assert(result.refused && result.reason == "position-units-mismatch");
        assert(h.wire.equity_calls == 0);
    }
    {
        Harness h;
        h.wire.default_units = 20000001;
        h.wire.position_reads = {{20000001, 0.0413}, {20000001, 0.0413}};
        const AdoptStartResult result = run_adopt_start(h.venue, up_bound(), fast_timing());
        assert(result.refused && result.reason == "position-off-grid");
        assert(h.wire.equity_calls == 0);
    }
}

void test_unstable_q_and_late_fill()
{
    // q never stabilises (alternating 2 and 1 contracts): bounded attempts, then refuse without adopting.
    {
        Harness h;
        h.wire.position_reads = {{20000000, 0.0413},
                                 {10000000, 0.0413},
                                 {20000000, 0.0413},
                                 {10000000, 0.0413},
                                 {20000000, 0.0413},
                                 {10000000, 0.0413}};
        const AdoptStartResult result = run_adopt_start(h.venue, up_bound(), fast_timing());
        assert(result.refused && result.reason == "position-unstable");
        assert(h.wire.position_full_calls == 6);
        assert(h.wire.equity_calls == 0);
    }
    // A late fill between the two reads: the first attempt sees 2 then 1 (unstable); the retry re-reads and adopts the
    // current 1 contract, never the stale 2.
    {
        Harness h;
        h.wire.position_reads = {{20000000, 0.0413}, {10000000, 0.0413}, {10000000, 0.0413}, {10000000, 0.0413}};
        const AdoptStartResult result = run_adopt_start(h.venue, up_bound(), fast_timing());
        expect_adopted(result, 10000000);
        assert(result.q_contracts == 1);
        assert(h.wire.position_full_calls == 4);
    }
    // A pending order reappears after the first q read: the sequence retries the cancel loop and cancels it too.
    {
        Harness h;
        h.wire.pending_this = {11};
        h.wire.pending_appears_after_read = 1;
        h.wire.pending_appears_id = 90;
        h.wire.position_reads = {{20000000, 0.0413}, {20000000, 0.0413}, {20000000, 0.0413}};
        const AdoptStartResult result = run_adopt_start(h.venue, up_bound(), fast_timing());
        expect_adopted(result, 20000000);
        assert(result.cancels_sent == 2);
        assert(has_frame(h.wire, "CANCEL 11") && has_frame(h.wire, "CANCEL 90"));
        assert(h.wire.pending_this.empty());
    }
}

void test_over_bound_refuse_and_drain()
{
    // Over L_max with the default `refuse`: refuse, name the arithmetic, never place or close anything, never adopt.
    {
        Harness h;
        h.wire.default_units = 125 * 10000000LL;
        h.wire.position_reads = {{125 * 10000000LL, 0.0413}, {125 * 10000000LL, 0.0413}};
        const AdoptStartResult result = run_adopt_start(h.venue, up_bound(), fast_timing());
        assert(result.refused);
        assert(result.reason.rfind("position-over-bound", 0) == 0);
        assert(result.reason.find("l_max_ct=124") != std::string::npos);
        assert(result.q_units == 0);
        assert(!any_frame_starts_with(h.wire, "ORDER"));
        assert(!any_frame_starts_with(h.wire, "CLOSE"));
    }
    // Over exposure with K=0 and a 500-contract row cap: the exposure rule is what refuses.
    {
        Harness h;
        AdoptBoundInputs row = up_bound();
        row.usd_cap_k = 0.0;
        row.inventory_limit_units = 500 * 10000000LL;
        row.max_exposure_usd = 10.0;
        h.wire.position_reads = {{30 * 10000000LL, 0.0413}, {30 * 10000000LL, 0.0413}};
        const AdoptStartResult result = run_adopt_start(h.venue, row, fast_timing());
        assert(result.refused);
        assert(result.reason.rfind("position-over-bound", 0) == 0);
        assert(result.reason.find("exposure_usd=12.39") != std::string::npos);
        assert(result.reason.find("cap_usd=10") != std::string::npos);
    }
    // `adopt_over_cap: drain` (owner-only, explicit): adopt the over-bound position to be worked down closing-side
    // only through the Phase 1 clamp -- no flatten, no order, never a flip.
    {
        Harness h;
        AdoptBoundInputs drain = up_bound();
        drain.adopt_over_cap = "drain";
        h.wire.position_reads = {{200 * 10000000LL, 0.0413}, {200 * 10000000LL, 0.0413}};
        const AdoptStartResult result = run_adopt_start(h.venue, drain, fast_timing());
        expect_adopted(result, 200 * 10000000LL);
        assert(result.drain);
        assert(result.q_contracts == 200);
        assert(result.l_max_ct == 124);
        assert(std::abs(result.exposure_usd - 82.6) < 1e-9);
        assert(!any_frame_starts_with(h.wire, "ORDER"));
        assert(!any_frame_starts_with(h.wire, "CLOSE"));
        assert(h.wire.cancel_frames == 0);
    }
}

void test_two_seat_instrument_isolation()
{
    // Two seats on one account: this seat's relay answer carries only this instrument's ids, and the adopted start
    // cancels only those. The other seat's resting orders are never asked for (no account-wide PENDING) and never
    // cancelled.
    Harness h;
    h.wire.pending_this = {11, 12};
    h.wire.pending_other = {31, 32};
    h.wire.position_reads = {{20000000, 0.0413}, {20000000, 0.0413}};
    const AdoptStartResult result = run_adopt_start(h.venue, up_bound(), fast_timing());
    expect_adopted(result, 20000000);
    assert(result.cancels_sent == 2);
    assert(h.wire.cancel_frames == 2);
    assert(h.wire.other_seat_cancel_frames == 0);
    assert(!has_frame(h.wire, "CANCEL 31") && !has_frame(h.wire, "CANCEL 32"));
    assert((h.wire.pending_other == std::vector<uint64_t>{31, 32}));
    assert(h.wire.account_pending_calls == 0);
    assert(!has_frame(h.wire, "PENDING"));
}

// ---------------------------------------------------------------------------------------------------------------------
// 3. Seeding: the ledger at the adoption basis, one closing fill, and the strategy's clocks.
// ---------------------------------------------------------------------------------------------------------------------
void test_portfolio_seeding()
{
    Portfolio portfolio(1000000, 500.0, 0.0, 1.0);  // UP-like: 1e6 units, price-quoted, multiplier 1
    portfolio.record_closed_trades(true);
    const uint64_t entry_ts = 123456;
    portfolio.adopt_position("UP-USDT-SWAP", 20000000, 100.5, 1000.0, entry_ts);
    const PortfolioPosition* held = portfolio.find_position("UP-USDT-SWAP");
    assert(held != nullptr);
    assert(held->quantity == 20000000);
    assert(std::abs(held->average_price - 100.5) < 1e-12);
    assert(held->entry_ts == entry_ts);
    assert(held->entry_fees == 0.0);
    assert(held->traded_quantity == 0);
    // Equity at adoption is exactly the venue equity: cash is the equity minus the position's marked value, and the
    // unrealized PnL is zero (the basis is the adoption mark).
    const PortfolioMetrics opening = portfolio.metrics();
    assert(opening.marks_complete);
    assert(std::abs(opening.equity - 1000.0) < 1e-9);
    assert(std::abs(opening.unrealized_pnl) < 1e-9);
    assert(std::abs(opening.cash - (1000.0 - 20.0 * 100.5)) < 1e-9);
    assert(opening.fees_paid == 0.0 && opening.realized_pnl == 0.0);
    // A mark move produces the session's unrealized PnL: 20 coins * (101.5 - 100.5) = +20.
    portfolio.mark_to_market({{"UP-USDT-SWAP", 101.5}});
    const PortfolioMetrics moved = portfolio.metrics();
    assert(std::abs(moved.unrealized_pnl - 20.0) < 1e-9);
    assert(std::abs(moved.equity - 1020.0) < 1e-9);
    // One closing fill at 101.5 with a 0.5 fee: realized = 20 - 0.5 = 19.5, no entry fee is charged a second time, and
    // the ledger's equity equals opening equity + (P2-P)*q - fee.
    ExecutionReport close;
    close.order_id = 1;
    close.symbol = "UP-USDT-SWAP";
    close.side = exchange::Side::Sell;
    close.exec_type = ExecType::Trade;
    close.price = 101.5;
    close.quantity = 20000000;
    close.fee = 0.5;
    close.liquidity_role = LiquidityRole::Taker;
    close.ts = entry_ts + 1000;
    portfolio.apply(close);
    // The ledger's next mark values the flat account at its cash: opening equity + (P2-P)*q - fee = 1000 + 20 - 0.5.
    portfolio.mark_to_market({{"UP-USDT-SWAP", 101.5}});
    const PortfolioMetrics after = portfolio.metrics();
    assert(std::abs(after.realized_pnl - 19.5) < 1e-9);
    assert(std::abs(after.fees_paid - 0.5) < 1e-9);
    assert(std::abs(after.equity - 1019.5) < 1e-9);
    assert(std::abs(after.cash - 1019.5) < 1e-9);
    assert(portfolio.find_position("UP-USDT-SWAP")->quantity == 0);
    const std::vector<ClosedTrade>& closed = portfolio.closed_trades();
    assert(closed.size() == 1);
    assert(std::abs(closed[0].entry_price - 100.5) < 1e-12);
    assert(std::abs(closed[0].exit_price - 101.5) < 1e-12);
    assert(std::abs(closed[0].pnl - 20.0) < 1e-9);
    assert(std::abs(closed[0].fee - 0.5) < 1e-9);  // exit fee only: entry_fees of the carried q were 0
    assert(closed[0].entry_ts == entry_ts);

    // Flat adoption: no position leg, cash = the venue equity, equity = the venue equity.
    Portfolio flat(1000000, 500.0, 0.0, 1.0);
    flat.adopt_position("UP-USDT-SWAP", 0, 100.5, 1000.0, entry_ts);
    assert(flat.find_position("UP-USDT-SWAP") == nullptr);
    assert(std::abs(flat.metrics().cash - 1000.0) < 1e-9);
    assert(std::abs(flat.metrics().equity - 1000.0) < 1e-9);
    assert(flat.metrics().marks_complete);
}

void test_strategy_seeding()
{
    constexpr uint64_t kAdoptTs = 1'800'000'000'000ULL;
    L2MarketMakerBaseConfig config;
    config.risk.inventory_limit = 100000000;
    config.risk.max_hold_seconds = 600.0;
    config.risk.aging_add_stop_s = 300.0;
    config.quote.order_size = 10000000;
    config.quote.base_spread = 1.0;
    config.quote.tick_size = 0.5;
    config.signal.signal_mode = L2SignalMode::Baseline;
    InspectableStrategy strategy(config);
    strategy.adopt_position(20000000, 100.5, kAdoptTs);
    assert(strategy.net_position() == 20000000);
    // The old sync_position leaves the entry basis at zero; adoption seeds it, so the open-PnL and episode measures are
    // not blind on a carried position.
    {
        InspectableStrategy synced(config);
        synced.sync_position(20000000);
        const L2MarketView view{.symbol = "UP-USDT-SWAP",
                                .ts = kAdoptTs,
                                .top = TopOfBook{100.0, 100, 101.0, 100},
                                .micro_price = 100.5};
        synced.on_l2_market_view(view);
        assert(synced.open_pnl_bps() == 0.0);
        assert(synced.episode_adverse_ticks() == 0.0);
    }
    // View at the adoption mid: age 0, open PnL 0, episode 0.
    strategy.on_l2_market_view(L2MarketView{.symbol = "UP-USDT-SWAP",
                                            .ts = kAdoptTs,
                                            .top = TopOfBook{100.0, 100, 101.0, 100},
                                            .micro_price = 100.5});
    assert(std::abs(strategy.hold_age_seconds()) < 1e-9);
    assert(std::abs(strategy.aging_age_seconds()) < 1e-9);
    assert(std::abs(strategy.open_pnl_bps()) < 1e-9);
    assert(std::abs(strategy.episode_adverse_ticks()) < 1e-9);
    // Ten seconds later the mid is 101.5: the hold/aging clocks read 10 s from adoption, open PnL is
    // (101.5-100.5)/101.5*1e4 bps and the episode's adverse displacement is (100.5-101.5)/0.5 = -2 ticks.
    strategy.on_l2_market_view(L2MarketView{.symbol = "UP-USDT-SWAP",
                                            .ts = kAdoptTs + 10000,
                                            .top = TopOfBook{101.0, 100, 102.0, 100},
                                            .micro_price = 101.5});
    assert(std::abs(strategy.hold_age_seconds() - 10.0) < 1e-9);
    assert(std::abs(strategy.aging_age_seconds() - 10.0) < 1e-9);
    assert(std::abs(strategy.open_pnl_bps() - (101.5 - 100.5) / 101.5 * 1e4) < 1e-6);
    assert(std::abs(strategy.episode_adverse_ticks() - (-2.0)) < 1e-9);
    // A flat adoption clears the carried entry (mirror of sync_position(0)).
    InspectableStrategy flat(config);
    flat.adopt_position(20000000, 100.5, kAdoptTs);
    flat.adopt_position(0, 100.5, kAdoptTs + 10000);
    assert(flat.net_position() == 0);
    assert(flat.open_pnl_bps() == 0.0);
    assert(flat.hold_age_seconds() == 0.0);
    assert(flat.aging_age_seconds() == 0.0);
}

// ---------------------------------------------------------------------------------------------------------------------
// 4. Adopted drain: closing side only through the Phase 1 clamp, clamped to |q|, never a flip, silent at flat.
// ---------------------------------------------------------------------------------------------------------------------
void test_adopted_drain_clamp()
{
    L2MarketMakerBaseConfig config;
    config.risk.inventory_limit = 100000000;
    config.quote.order_size = 20000000;  // a 2-contract clip
    config.quote.base_spread = 1.0;
    config.quote.tick_size = 0.5;
    config.quote.min_order_quantity = 1;
    config.signal.signal_mode = L2SignalMode::Baseline;
    InspectableStrategy strategy(config);
    // Adopt a 1-contract long and hold it closing-side only (what L2Session::adopt_start_position does for drain).
    strategy.adopt_position(10000000, 100.5, 1'800'000'000'000ULL);
    strategy.set_regime(RegimeMode::ReduceOnly, 0, 0, 0.0, 0.0);
    assert(strategy.exits_only_required());
    const TopOfBook top{100.0, 100, 101.0, 100};
    const std::vector<StrategyOrder> orders = strategy.quote("UP-USDT-SWAP", top, 100.5);
    assert(!orders.empty());
    uint64_t total = 0;
    for (const StrategyOrder& order : orders)
    {
        // Closing side only (a long position closes by selling), and never more than the carried quantity.
        assert(order.side == Side::Sell);
        assert(order.quantity <= 10000000);
        assert(order.post_only);
        assert(!order.reduce_only);
        total += order.quantity;
    }
    assert(total == 10000000);  // the 2-contract clip was clamped to the 1-contract position, never rounded up
    // At flat the hold is silent: nothing adds and nothing flips.
    strategy.adopt_position(0, 100.5, 1'800'000'000'000ULL);
    const std::vector<StrategyOrder> flat_orders = strategy.quote("UP-USDT-SWAP", top, 100.5);
    assert(flat_orders.empty());
}

// ---------------------------------------------------------------------------------------------------------------------
// 5. Pipeline adoption seeding: the never-flip latch, the exposure/position gates, the peak-exposure report and the
//    close-out read the pipeline's own fill accounting, not the strategy's. Without seeding the adopted position there,
//    an adopted drain's closing orders were refused as "not reducing" and a close-out/kill exit saw flat.
// ---------------------------------------------------------------------------------------------------------------------
void test_pipeline_adoption_seeding()
{
    test_support::TempFile orders_file("adopt_pipeline_orders.csv");
    test_support::TempFile trades_file("adopt_pipeline_trades.csv");
    std::ofstream orders = orders_file.open();
    std::ofstream trades = trades_file.open();
    L2MarketMakerBaseConfig config;
    config.risk.inventory_limit = 100000;
    config.quote.order_size = 20000;
    config.quote.min_order_quantity = 10000;
    config.quote.base_spread = 4.0;
    config.quote.tick_size = 0.1;
    config.signal.signal_mode = L2SignalMode::Baseline;
    L2MarketMakerBase strategy(config);
    MatchingEngine engine(0.1, FeeSchedule{.maker_rate = 0.0002,
                                            .taker_rate = 0.0005,
                                            .quantity_scale = 1000000,
                                            .unit_notional_usd = 0.0});
    Portfolio portfolio(1000000, 1000.0, 0.0, 1.0);
    Pipeline pipeline(orders, trades, strategy, engine, portfolio, 0.1);
    pipeline.set_collateral(1000.0, 0.0, 1000000, 1.0);
    const uint64_t ts = 1'800'000'000'000ULL;
    // A 20-contract long against a 10-contract cap, adopted in drain: closing-side only, never a flip.
    strategy.adopt_position(200000, 6421.1, ts);
    strategy.set_regime(RegimeMode::ReduceOnly, 0, 0, 0.0, 0.0);
    pipeline.adopt_position(200000, 6421.1);
    pipeline.process_l2_market_view(L2MarketView{.symbol = "BTC-USDT-SWAP",
                                                 .ts = ts,
                                                 .top = TopOfBook{6421.0, 100, 6421.2, 100},
                                                 .micro_price = 6421.1});
    const RunSummary after = pipeline.summary();
    // The closing sell passes the pipeline's exits_only latch because the fill accounting knows the carried long:
    // 20 contracts * 6421.1 * 0.01 = 1284.22 USD of adopted exposure, and the strategy's position agrees with it.
    assert(after.submitted_orders == 1);
    assert(after.strategy_position_mismatches == 0);
    assert(after.max_abs_exposure_usd > 1200.0 && after.max_abs_exposure_usd < 1400.0);
    // The close-out reads the same adopted position: attempted, position = 200,000 units, and the in-process book has
    // no resting liquidity, so the residual stays the adopted quantity rather than a zero read from a flat accounting.
    const WindDownSummary close = pipeline.close_out(ts + 1);
    assert(close.attempted());
    assert(close.position == 200000);
    // The in-process book here holds only the view's displayed size, so the close fills what is there and leaves the
    // rest: the point is that the close-out saw the carried position (position = 200,000) rather than flat.
    assert(close.closed_quantity > 0);
    assert(close.residual == 200000 - static_cast<int64_t>(close.closed_quantity));
}
}  // namespace

int main()
{
    test_bound_arithmetic();
    test_adopt_flat();
    test_adopt_long_pending_two_to_zero();
    test_adopt_short();
    test_old_relay_refused_before_cancel();
    test_pending_unavailable();
    test_pending_not_draining();
    test_position_and_equity_unknowns();
    test_unstable_q_and_late_fill();
    test_over_bound_refuse_and_drain();
    test_two_seat_instrument_isolation();
    test_portfolio_seeding();
    test_strategy_seeding();
    test_adopted_drain_clamp();
    test_pipeline_adoption_seeding();
    return 0;
}
