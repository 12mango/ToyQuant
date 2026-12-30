#include "app/runtime_state.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unistd.h>

namespace
{
std::string escape(const std::string& text)
{
    std::string out;
    out.reserve(text.size());
    for (const char c : text)
    {
        if (c == '"' || c == '\\')
            out.push_back('\\');
        out.push_back(c);
    }
    return out;
}

std::string utc_iso(int64_t ms)
{
    if (ms <= 0)
        return "";
    // A fixed `YYYY-MM-DDTHH:MM:SSZ` from the epoch, enough for a reader and for an equality between two files.
    const std::time_t seconds = static_cast<std::time_t>(ms / 1000);
    std::tm parted{};
    gmtime_r(&seconds, &parted);
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02dT%02d:%02d:%02dZ", parted.tm_year + 1900,
                  parted.tm_mon + 1, parted.tm_mday, parted.tm_hour, parted.tm_min, parted.tm_sec);
    return buffer;
}

// The hot-config doubles are compared against the sidecar and the tracked profile, so they travel with the same
// %.15g canonical form the config hash uses rather than the stream's default six significant digits.
std::string decimal(double value)
{
    if (value == 0.0)
        return "0";
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%.15g", value);
    return buffer;
}
}  // namespace

std::string runtime_utc_iso(int64_t ms) { return utc_iso(ms); }

std::string runtime_state_json(const RuntimeState& state)
{
    std::ostringstream out;
    out << "{"
        << "\"regime\":\"" << escape(state.regime) << "\""
        << ",\"order_size\":" << state.order_size
        << ",\"inventory_limit\":" << state.inventory_limit
        << ",\"spread_ticks\":" << state.spread_ticks
        << ",\"skew_bps\":" << state.skew_bps
        << ",\"position_units\":" << state.position_units
        << ",\"mid\":" << state.mid
        << ",\"schedule_hash\":\"" << escape(state.schedule_hash) << "\""
        << ",\"schedule_rows\":" << state.schedule_rows
        << ",\"next_boundary_utc\":\"" << escape(state.next_boundary_utc) << "\""
        << ",\"last_transition_utc\":\"" << escape(state.last_transition_utc) << "\""
        << ",\"last_event_utc_ms\":" << state.last_event_utc_ms
        << ",\"pid\":" << state.pid
        << ",\"halted\":" << (state.halted ? "true" : "false")
        << ",\"depth_depletion_triggers_bid\":" << state.depth_depletion_triggers_bid
        << ",\"depth_depletion_triggers_ask\":" << state.depth_depletion_triggers_ask
        << ",\"adapter_cap\":" << (state.adapter_cap ? "true" : "false")
        << ",\"orders_sent\":" << state.orders_sent
        << ",\"max_orders\":" << state.max_orders
        << ",\"refused_by_adapter\":" << state.refused_by_adapter
        << ",\"refused_delta\":" << state.refused_delta
        << ",\"risk_paused\":" << (state.risk_paused ? "true" : "false")
        << ",\"kill_switch\":" << (state.kill_switch ? "true" : "false")
        << ",\"jump_pauses\":" << state.jump_pauses
        << ",\"advance_skips\":" << state.advance_skips
        << ",\"venue_rate_limited\":" << state.venue_rate_limited
        << ",\"venue_rate_limited_delta\":" << state.venue_rate_limited_delta
        << ",\"venue_orders_per_second\":" << state.venue_orders_per_second
        << ",\"risk_orders_per_second\":" << state.risk_orders_per_second
        << ",\"risk_order_burst\":" << state.risk_order_burst
        // Phase 2 (V2 §2.2): the effective hot config and the reload audit. Appended after the older keys so a
        // reader of the pre-reload file finds every key it knew in the same place.
        << ",\"target_notional_usd\":" << decimal(state.target_notional_usd)
        << ",\"usd_cap_k\":" << decimal(state.usd_cap_k)
        << ",\"kill_switch_loss_usd\":" << decimal(state.kill_switch_loss_usd)
        << ",\"max_exposure_usd\":" << decimal(state.max_exposure_usd)
        << ",\"refresh_price_bps\":" << decimal(state.refresh_price_bps)
        << ",\"refresh_price_ticks\":" << state.refresh_price_ticks
        << ",\"as_skew_bps\":" << decimal(state.as_skew_bps)
        << ",\"skew_limit\":" << state.skew_limit
        << ",\"linear_skew_off\":" << (state.linear_skew_off ? "true" : "false")
        << ",\"as_skew_steady\":" << (state.as_skew_steady ? "true" : "false")
        << ",\"as_skew_vol_scale_ref_bps\":" << decimal(state.as_skew_vol_scale_ref_bps)
        << ",\"as_skew_inward_round\":" << (state.as_skew_inward_round ? "true" : "false")
        << ",\"mode\":\"" << escape(state.mode) << "\""
        << ",\"drain\":" << (state.drain ? "true" : "false")
        << ",\"drain_reason\":\"" << escape(state.drain_reason) << "\""
        << ",\"config_hash\":\"" << escape(state.config_hash) << "\""
        << ",\"config_version\":" << state.config_version
        << ",\"last_reload_utc\":\"" << escape(state.last_reload_utc) << "\""
        << ",\"reload_refusals\":" << state.reload_refusals
        << ",\"starting_position_mode\":\"" << escape(state.starting_position_mode) << "\""
        << ",\"adopted_position_units\":" << state.adopted_position_units
        << ",\"adoption_mark\":" << state.adoption_mark
        << ",\"opening_equity_usd\":" << state.opening_equity_usd
        << ",\"adopted_at_utc\":\"" << escape(state.adopted_at_utc) << "\""
        << ",\"pending_at_start\":" << state.pending_at_start
        << ",\"adopted_drain\":" << (state.adopted_drain ? "true" : "false") << "}\n";
    return out.str();
}

bool write_runtime_state(const std::string& path, const RuntimeState& state, std::string& error)
{
    if (path.empty())
        return true;
    const std::filesystem::path target(path);
    const std::filesystem::path staging = target.string() + ".tmp";
    std::ofstream out(staging, std::ios::trunc);
    if (!out)
    {
        error = "runtime_state: cannot open " + staging.string();
        return false;
    }
    out << runtime_state_json(state);
    out.close();
    if (!out)
    {
        error = "runtime_state: cannot write " + staging.string();
        return false;
    }
    std::error_code code;
    std::filesystem::rename(staging, target, code);
    if (code)
    {
        error = "runtime_state: cannot rename " + staging.string() + " to " + target.string() + ": " +
                code.message();
        return false;
    }
    return true;
}
