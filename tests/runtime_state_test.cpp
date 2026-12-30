#include <cassert>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "app/runtime_state.h"

// Phase 5a (S5): the runtime state file the health check reads. The keys are stable and the write is atomic.
int main()
{
    RuntimeState state;
    state.regime = "standby";
    state.order_size = 10000000;
    state.inventory_limit = 190000000;
    state.spread_ticks = 3.0;
    state.skew_bps = 0.0;
    state.position_units = -20000000;
    state.mid = 0.12015;
    state.schedule_hash = "deadbeef";
    state.schedule_rows = 5;
    state.next_boundary_utc = "2026-12-07T09:00:00Z";
    state.last_transition_utc = "2026-12-07T06:00:00Z";
    state.last_event_utc_ms = 1793610038691;
    state.pid = 4242;
    state.halted = true;
    state.depth_depletion_triggers_bid = 3;
    state.depth_depletion_triggers_ask = 1;
    // The adapter cap latch and the order-budget counters: the guard and health check read these, and `halted` stays
    // the kill-switch lock latch rather than the adapter cap (2026-12-18).
    state.adapter_cap = true;
    state.orders_sent = 4000;
    state.max_orders = 4000;
    state.refused_by_adapter = 123;
    state.refused_delta = 7;
    state.risk_paused = true;
    state.kill_switch = false;
    // The strategy's own halt/skip counters: `jump_pauses` separates the jump cooldown from the aggregate
    // `risk_pause_count`, and `advance_skips` is the advance debounce's count.
    state.jump_pauses = 4;
    state.advance_skips = 9;
    // The adapter rate-bound counter and the configured allowance windows: the daily report reads these on a
    // scheduled standby close, where no process-end [VENUE] line exists.
    state.venue_rate_limited = 6;
    state.venue_rate_limited_delta = 2;
    state.venue_orders_per_second = 20;
    state.risk_orders_per_second = 20.0;
    state.risk_order_burst = 4;
    // Phase 2 (V2 §2.2): the effective hot config and the reload audit.
    state.target_notional_usd = 10.75;
    state.usd_cap_k = 12.0;
    state.kill_switch_loss_usd = 23.58;
    state.max_exposure_usd = 193.5;
    state.refresh_price_bps = 7.0;
    state.refresh_price_ticks = 0;
    state.as_skew_bps = 0.0;
    state.skew_limit = 0;
    state.linear_skew_off = true;
    state.as_skew_steady = true;
    state.as_skew_vol_scale_ref_bps = 32.0;
    state.as_skew_inward_round = false;
    state.mode = "schedule";
    state.drain = false;
    state.drain_reason = "none";
    state.config_hash = "config-hash-12";
    state.config_version = 2;
    state.last_reload_utc = "2026-12-31T01:05:03Z";
    state.reload_refusals = 2;
    // Phase 3 adoption markers, appended after the older keys: flat is the default and a carried window fills them.
    state.starting_position_mode = "venue-adopted";
    state.adopted_position_units = 20000000;
    state.adoption_mark = 0.0413;
    state.opening_equity_usd = 1970.76;
    state.adopted_at_utc = "2026-12-31T00:00:05Z";
    state.pending_at_start = 0;
    state.adopted_drain = true;
    const std::string json = runtime_state_json(state);
    assert(json.find("\"regime\":\"standby\"") != std::string::npos);
    assert(json.find("\"order_size\":10000000") != std::string::npos);
    assert(json.find("\"position_units\":-20000000") != std::string::npos);
    assert(json.find("\"schedule_rows\":5") != std::string::npos);
    assert(json.find("\"halted\":true") != std::string::npos);
    assert(json.find("\"pid\":4242") != std::string::npos);
    assert(json.find("\"depth_depletion_triggers_bid\":3") != std::string::npos);
    assert(json.find("\"depth_depletion_triggers_ask\":1") != std::string::npos);
    assert(json.find("\"adapter_cap\":true") != std::string::npos);
    assert(json.find("\"orders_sent\":4000") != std::string::npos);
    assert(json.find("\"max_orders\":4000") != std::string::npos);
    assert(json.find("\"refused_by_adapter\":123") != std::string::npos);
    assert(json.find("\"refused_delta\":7") != std::string::npos);
    assert(json.find("\"risk_paused\":true") != std::string::npos);
    assert(json.find("\"kill_switch\":false") != std::string::npos);
    // The halt/skip counters are appended at the end as numbers, so a reader of the older file finds every key it
    // knew in the same order and a new reader sees the jump count apart from the aggregate risk pauses.
    assert(json.find("\"jump_pauses\":4") != std::string::npos);
    assert(json.find("\"advance_skips\":9") != std::string::npos);
    assert(json.find("\"venue_rate_limited\":6") != std::string::npos);
    assert(json.find("\"venue_rate_limited_delta\":2") != std::string::npos);
    assert(json.find("\"venue_orders_per_second\":20") != std::string::npos);
    assert(json.find("\"risk_orders_per_second\":20") != std::string::npos);
    assert(json.find("\"risk_order_burst\":4") != std::string::npos);
    assert(json.find("\"starting_position_mode\":\"venue-adopted\"") != std::string::npos);
    assert(json.find("\"adopted_position_units\":20000000") != std::string::npos);
    assert(json.find("\"adoption_mark\":0.0413") != std::string::npos);
    assert(json.find("\"opening_equity_usd\":1970.76") != std::string::npos);
    assert(json.find("\"adopted_at_utc\":\"2026-12-31T00:00:05Z\"") != std::string::npos);
    assert(json.find("\"pending_at_start\":0") != std::string::npos);
    assert(json.find("\"adopted_drain\":true") != std::string::npos);
    assert(json.find("\"kill_switch\":false,\"jump_pauses\":4,\"advance_skips\":9,"
                    "\"venue_rate_limited\":6,\"venue_rate_limited_delta\":2,\"venue_orders_per_second\":20,"
                    "\"risk_orders_per_second\":20,\"risk_order_burst\":4,") != std::string::npos);
    // The V2 §2.2 hot-config fields travel after the older keys; the 15-digit decimals match the config hash's
    // canonical form so a reader can compare a runtime field to the sidecar without rounding.
    assert(json.find("\"target_notional_usd\":10.75") != std::string::npos);
    assert(json.find("\"usd_cap_k\":12") != std::string::npos);
    assert(json.find("\"kill_switch_loss_usd\":23.58") != std::string::npos);
    assert(json.find("\"max_exposure_usd\":193.5") != std::string::npos);
    assert(json.find("\"refresh_price_bps\":7,\"refresh_price_ticks\":0") != std::string::npos);
    assert(json.find("\"as_skew_bps\":0,\"skew_limit\":0") != std::string::npos);
    assert(json.find("\"linear_skew_off\":true,\"as_skew_steady\":true") != std::string::npos);
    assert(json.find("\"as_skew_vol_scale_ref_bps\":32,\"as_skew_inward_round\":false") != std::string::npos);
    assert(json.find("\"mode\":\"schedule\",\"drain\":false,\"drain_reason\":\"none\"") != std::string::npos);
    // Phase 3 adoption markers follow the hot-config keys: the contiguous tail of the file carries both sets, and a
    // default-constructed state is flat/zero so a run that never adopted does not claim otherwise.
    assert(json.find("\"config_hash\":\"config-hash-12\",\"config_version\":2,"
                    "\"last_reload_utc\":\"2026-12-31T01:05:03Z\",\"reload_refusals\":2,"
                    "\"starting_position_mode\":\"venue-adopted\",\"adopted_position_units\":20000000,"
                    "\"adoption_mark\":0.0413,\"opening_equity_usd\":1970.76,"
                    "\"adopted_at_utc\":\"2026-12-31T00:00:05Z\",\"pending_at_start\":0,"
                    "\"adopted_drain\":true}") != std::string::npos);
    {
        const RuntimeState flat;
        const std::string flat_json = runtime_state_json(flat);
        assert(flat_json.find("\"starting_position_mode\":\"flat\"") != std::string::npos);
        assert(flat_json.find("\"adopted_position_units\":0") != std::string::npos);
        assert(flat_json.find("\"adopted_at_utc\":\"\"") != std::string::npos);
        assert(flat_json.find("\"adopted_drain\":false") != std::string::npos);
    }
    // The old keys keep their order and values: a reader of the pre-2026-12-18 file still finds them where it did.
    assert(json.find("\"halted\":true,\"depth_depletion_triggers_bid\":3") != std::string::npos);
    // The escape: a mode string can never break the one-line JSON.
    state.regime = "a\"b";
    assert(runtime_state_json(state).find("\"regime\":\"a\\\"b\"") != std::string::npos);

    // The atomic write leaves no temp file and reads back what was written; an empty path is a no-op.
    const auto dir = std::filesystem::temp_directory_path() / "tq_runtime_state_test";
    std::filesystem::create_directories(dir);
    const auto path = dir / "runtime.json";
    std::string error;
    state.regime = "standby";
    assert(write_runtime_state(path.string(), state, error));
    std::ifstream in(path);
    const std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    assert(content.find("\"regime\":\"standby\"") != std::string::npos);
    // The atomic write round-trips the new counters beside the old keys.
    assert(content.find("\"jump_pauses\":4") != std::string::npos);
    assert(content.find("\"advance_skips\":9") != std::string::npos);
    assert(!std::filesystem::exists(path.string() + ".tmp"));
    assert(write_runtime_state("", state, error));
    std::filesystem::remove_all(dir);

    // The UTC helper is the reader's clock: 1793610038691 is 2026-11-02T09:00:38Z.
    assert(runtime_utc_iso(1793610038691) == "2026-11-02T09:00:38Z");
    assert(runtime_utc_iso(0).empty());
    return 0;
}
