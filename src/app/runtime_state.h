#pragma once

#include <cstdint>
#include <string>

// Phase 5a (the plan's S5): the seat's runtime state, written atomically to `--runtime-json=` so the health check can
// compare what the engine is doing against the schedule it should be doing -- at an instant, not from the journal.
// The file carries the state machine's row (mode and parameters), the position, the next boundary and the halted
// latch; the seat is named by the file's own path, never by the trade flags.
struct RuntimeState
{
    std::string regime;          // active | reduce_only | wind_down | standby | halted
    uint64_t order_size{0};
    uint64_t inventory_limit{0};
    double spread_ticks{0.0};
    double skew_bps{0.0};
    int64_t position_units{0};
    double mid{0.0};
    // The schedule's hash and the row count: a reload changes them, and the health check compares them with the
    // expected row set without parsing the yaml.
    std::string schedule_hash;
    int schedule_rows{0};
    // The next regime boundary in UTC (empty at the day's end), the last transition's UTC clock, the last market
    // event's UTC clock, the process id and the kill-switch latch.
    std::string next_boundary_utc;
    std::string last_transition_utc;
    int64_t last_event_utc_ms{0};
    long pid{0};
    bool halted{false};
    // The adapter's local session order cap latch: a terminal fact for this process (`halted` remains the kill-switch
    // lock latch, and a latched seat does not write that lock). The order budget and refusal counters travel beside
    // it so a guard or status read can tell a spent cap from a normal risk pause or a scheduled standby, and a
    // `refused_delta >= 10` storm from a quote.
    bool adapter_cap{false};
    uint64_t orders_sent{0};
    uint64_t max_orders{0};
    uint64_t refused_by_adapter{0};
    uint64_t refused_delta{0};
    bool risk_paused{false};
    bool kill_switch{false};
    // The #4 depth-depletion retreat's per-side arming counts (P0.1): the live canary's own measurement of how often
    // the pre-warning fired, which the order stream alone cannot separate from the ordinary re-quote.
    uint64_t depth_depletion_triggers_bid{0};
    uint64_t depth_depletion_triggers_ask{0};
    // The strategy's own counters at the same beat: `jump_pauses` isolates the live maker's jump-cooldown triggers
    // (the aggregate `risk_pause_count` in `[STRATEGY_METRICS]` counts jump cooldown and speed-halt pauses together,
    // so the two are not nested), and `advance_skips` counts sides the 40 s advance debounce held back. Both are 0
    // when the strategy does not run those rules.
    uint64_t jump_pauses{0};
    uint64_t advance_skips{0};
    // The adapter's rate-bound refusals and the allowance windows the daily report reads on a scheduled ACTIVE->STANDBY
    // close (no process-end `[VENUE]` line): cumulative since process start, per-beat delta, the adapter's rolling
    // window and the local risk bucket's refill/burst. Appended after the older keys so a reader of the older file finds
    // every key it knew in the same place; `venue_rate_limited` is the same counter the `[VENUE]` line prints as
    // `rate_limited`, and `risk_orders_per_second`/`risk_order_burst` mirror `[RISK]`'s levers.
    uint64_t venue_rate_limited{0};
    uint64_t venue_rate_limited_delta{0};
    uint64_t venue_orders_per_second{0};
    double risk_orders_per_second{0.0};
    uint64_t risk_order_burst{0};
    // Phase 2 (lane B, V2 §2.2): the effective hot config and the reload audit, so verify/health/report never read a
    // stale N0/stop/exposure/refresh after a SIGHUP and a reload that changed memory but not this file is a visible
    // failure. `config_hash` is the canonical hash of the effective hot config (a v2 sidecar's `config_hash` when
    // one has been applied, the startup flags' hash before that); `last_reload_utc` is the last APPLIED sidecar's
    // `at` (empty before any); `reload_refusals` counts refused sidecars and `config_version` is the last applied
    // sidecar's version (1 = startup flags or a v1 schedule-only reload; 2 = the first v2 snapshot, +1 per applied v2). `drain` is the invariant's current state and `drain_reason` names why.
    double target_notional_usd{0.0};
    double usd_cap_k{0.0};
    double kill_switch_loss_usd{0.0};
    double max_exposure_usd{0.0};
    double refresh_price_bps{0.0};
    uint64_t refresh_price_ticks{0};
    double as_skew_bps{0.0};
    int64_t skew_limit{0};
    bool linear_skew_off{false};
    bool as_skew_steady{false};
    double as_skew_vol_scale_ref_bps{0.0};
    bool as_skew_inward_round{false};
    std::string mode;
    bool drain{false};
    std::string drain_reason;
    std::string config_hash;
    int config_version{1};
    std::string last_reload_utc;
    uint64_t reload_refusals{0};
    // Phase 3 (stateless Exchange-SSOT start): the adoption markers. `starting_position_mode` is `flat` (the default,
    // and every run that did not adopt) or `venue-adopted`; the rest are the adopted position, its accounting basis and
    // the three start facts verify/health/report read: `adopted_position_units` is the venue net q at adoption,
    // `adoption_mark` the venue mark at adoption, `opening_equity_usd` the venue equity at adoption (the ledger's
    // opening cash), `adopted_at_utc` the adoption moment, and `pending_at_start` the instrument pending count
    // confirmed 0 before adoption. All zero/empty on a flat start. Appended after the older keys so a reader of the
    // older file finds every key it knew in the same place.
    std::string starting_position_mode{"flat"};
    int64_t adopted_position_units{0};
    double adoption_mark{0.0};
    double opening_equity_usd{0.0};
    std::string adopted_at_utc;
    uint64_t pending_at_start{0};
    // True while an adopted over-bound position is held closing-side-only (`adopt_over_cap: drain`) across every
    // schedule row: the runtime regime is then `reduce_only` whatever the row says, and health_schedule compares the
    // row's clip/cap/spread against that hold instead of reading the regime as a mismatch.
    bool adopted_drain{false};
};

// The JSON, one line: stable keys, no whitespace beyond the separators, so a shell check can read it and a diff reads.
[[nodiscard]] std::string runtime_utc_iso(int64_t ms);

[[nodiscard]] std::string runtime_state_json(const RuntimeState& state);

// The atomic write: a sibling temp file and a rename, so a reader never sees half a state file. Returns false with a
// sentence when the directory is missing or the write fails.
bool write_runtime_state(const std::string& path, const RuntimeState& state, std::string& error);
