#include "app/hot_config.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <utility>
#include <vector>

#include "app/app_config.h"
#include "app/regime_schedule.h"
#include "exchange/iteration_policy.h"
#include "lines/venue_auth.h"
#include "strategy/maker/regime_mode.h"

namespace
{
// The open-ended "changed" mark: two doubles within this are the same field, because a canonical decimal written at
// %.15g cannot move a value by more than one ulp and a reload that changes nothing must report `changed=` empty.
constexpr double kSameEpsilon = 1e-12;

bool same_number(double a, double b)
{
    return std::abs(a - b) <= kSameEpsilon * std::max({1.0, std::abs(a), std::abs(b)});
}

std::string trim_number(double value)
{
    if (value == 0.0) return "0";  // -0.0 and 0.0 are one zero
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%.15g", value);
    return buffer;
}

std::string short_hash(const std::string& hash)
{
    if (hash.empty()) return "-";
    return hash.substr(0, 12);
}

// One payload field as `key=value\n`; numeric formatting is the canonical decimal both sides share.
template <typename T>
void append_field(std::string& out, const char* key, const T& value)
{
    out += key;
    out += '=';
    out += std::to_string(value);
    out += '\n';
}

void append_number(std::string& out, const char* key, double value)
{
    out += key;
    out += '=';
    out += trim_number(value);
    out += '\n';
}

void append_bool(std::string& out, const char* key, bool value)
{
    out += key;
    out += '=';
    out += value ? "true" : "false";
    out += '\n';
}

// The canonical field order: schedule identity first, then the scalar hot set in the V2 allowlist order.
constexpr const char* kCanonicalOrder[] = {
    "rows",
    "schedule",
    "mode",
    "target_notional_usd",
    "usd_cap_k",
    "usd_cap_stop_mult",
    "usd_cap_exposure_mult",
    "kill_switch_loss_usd",
    "max_exposure_usd",
    "inventory_limit",
    "refresh_price_bps",
    "refresh_price_ticks",
    "as_skew_bps",
    "skew_limit",
    "linear_skew_off",
    "as_skew_steady",
    "as_skew_vol_scale_ref_bps",
    "as_skew_inward_round",
};

std::string field_value(const EffectiveHotConfig& c, const std::string& key)
{
    if (key == "rows") return std::to_string(c.schedule_rows);
    if (key == "schedule") return c.schedule;
    if (key == "mode") return c.mode;
    if (key == "target_notional_usd") return trim_number(c.target_notional_usd);
    if (key == "usd_cap_k") return trim_number(c.usd_cap_k);
    if (key == "usd_cap_stop_mult") return trim_number(c.usd_cap_stop_mult);
    if (key == "usd_cap_exposure_mult") return trim_number(c.usd_cap_exposure_mult);
    if (key == "kill_switch_loss_usd") return trim_number(c.kill_switch_loss_usd);
    if (key == "max_exposure_usd") return trim_number(c.max_exposure_usd);
    if (key == "inventory_limit") return std::to_string(c.inventory_limit);
    if (key == "refresh_price_bps") return trim_number(c.refresh_price_bps);
    if (key == "refresh_price_ticks") return std::to_string(c.refresh_price_ticks);
    if (key == "as_skew_bps") return trim_number(c.as_skew_bps);
    if (key == "skew_limit") return std::to_string(c.skew_limit);
    if (key == "linear_skew_off") return c.linear_skew_off ? "true" : "false";
    if (key == "as_skew_steady") return c.as_skew_steady ? "true" : "false";
    if (key == "as_skew_vol_scale_ref_bps") return trim_number(c.as_skew_vol_scale_ref_bps);
    if (key == "as_skew_inward_round") return c.as_skew_inward_round ? "true" : "false";
    return "";
}

// The schedule row's cap for the minute, or 0 when the table is empty or the row carries no cap.
int64_t row_cap_at(const EffectiveHotConfig& config, int minute_of_day)
{
    if (config.schedule.empty()) return 0;
    std::vector<ScheduleRow> rows;
    std::string error;
    if (!parse_schedule(config.schedule, rows, error) || rows.empty()) return 0;
    const RegimeSchedule table(std::move(rows));
    return static_cast<int64_t>(table.at(minute_of_day).inventory_limit);
}

uint64_t row_clip_at(const EffectiveHotConfig& config, int minute_of_day)
{
    if (config.schedule.empty()) return 0;
    std::vector<ScheduleRow> rows;
    std::string error;
    if (!parse_schedule(config.schedule, rows, error) || rows.empty()) return 0;
    const RegimeSchedule table(std::move(rows));
    return table.at(minute_of_day).order_size;
}
}  // namespace

std::string hot_canonical_decimal(double value) { return trim_number(value); }

std::string hot_canonical_payload(const EffectiveHotConfig& config)
{
    std::string out;
    for (const char* key : kCanonicalOrder)
    {
        out += key;
        out += '=';
        out += field_value(config, key);
        out += '\n';
    }
    return out;
}

std::string hot_config_hash(const EffectiveHotConfig& config)
{
    return venue_auth::sha256_hex(hot_canonical_payload(config));
}

std::string hot_config_changed_fields(const EffectiveHotConfig& before, const EffectiveHotConfig& after)
{
    std::vector<std::string> changed;
    for (const char* key : kCanonicalOrder)
    {
        const std::string old_value = field_value(before, key);
        const std::string new_value = field_value(after, key);
        if (std::string(key) == "schedule")
        {
            // A schedule table is reported by identity: its text is long and the hash is what config_hash already
            // names; the rows count is its own entry. The hash comparison is the truth here.
            if (before.schedule_hash != after.schedule_hash)
                changed.push_back("schedule:" + short_hash(before.schedule_hash) + "->" + short_hash(after.schedule_hash));
            continue;
        }
        if (old_value != new_value) changed.push_back(std::string(key) + ":" + old_value + "->" + new_value);
    }
    std::string out;
    for (const auto& item : changed)
    {
        if (!out.empty()) out += ',';
        out += item;
    }
    return out;
}

bool hot_config_is_upsize(const EffectiveHotConfig& before, const EffectiveHotConfig& after)
{
    return after.target_notional_usd > before.target_notional_usd + kSameEpsilon ||
           after.usd_cap_k > before.usd_cap_k + kSameEpsilon ||
           after.kill_switch_loss_usd > before.kill_switch_loss_usd + kSameEpsilon ||
           after.max_exposure_usd > before.max_exposure_usd + kSameEpsilon ||
           after.inventory_limit > before.inventory_limit;
}

EffectiveHotConfig effective_hot_config_from_app_config(const AppConfig& config)
{
    EffectiveHotConfig hot;
    hot.target_notional_usd = config.target_notional_usd;
    hot.usd_cap_k = config.usd_cap_k;
    hot.usd_cap_stop_mult = config.usd_cap_stop_mult;
    hot.usd_cap_exposure_mult = config.usd_cap_exposure_mult;
    hot.kill_switch_loss_usd = config.kill_switch_loss_usd;
    hot.max_exposure_usd = config.max_exposure_usd;
    // Under the USD cap the live reader omits `--inventory-limit` (the profile's placeholder is inert), so the
    // engine's override is 0; off the cap it is the declared contract cap. One rule for both sides.
    hot.inventory_limit = config.usd_cap_k > 0.0 ? 0 : config.inventory_limit_override;
    hot.refresh_price_bps = config.refresh_price_bps;
    // The active_l2/flow factory's tick default when neither ruler is named; the bps ruler supersedes the tick form.
    hot.refresh_price_ticks = config.refresh_price_bps > 0.0
                                  ? 0
                                  : (config.refresh_price_ticks_override > 0 ? config.refresh_price_ticks_override : 2);
    hot.as_skew_bps = config.as_skew_bps;
    hot.skew_limit = config.skew_limit;
    hot.linear_skew_off = config.linear_skew_off;
    hot.as_skew_steady = config.as_skew_steady;
    hot.as_skew_vol_scale_ref_bps = config.as_skew_vol_scale_ref_bps;
    hot.as_skew_inward_round = config.as_skew_inward_round;
    hot.mode = "schedule";
    hot.schedule = config.schedule;
    if (!hot.schedule.empty())
    {
        std::vector<ScheduleRow> rows;
        std::string error;
        if (parse_schedule(hot.schedule, rows, error)) hot.schedule_rows = static_cast<int>(rows.size());
    }
    hot.schedule_hash = hot.schedule.empty() ? "" : venue_auth::sha256_hex(hot.schedule);
    hot.config_hash = hot_config_hash(hot);
    hot.apply_now = true;
    return hot;
}

int64_t hot_config_l_max_ct(const EffectiveHotConfig& config, int minute_of_day, double mark, double ct_val, double upc)
{
    if (config.usd_cap_k > 0.0 && config.target_notional_usd > 0.0 && mark > 0.0 && ct_val > 0.0)
    {
        const int64_t l0_ct = iteration::usd_cap_contracts(config.usd_cap_k, config.target_notional_usd, mark, ct_val);
        return l0_ct > 0 ? l0_ct : 0;
    }
    // K==0: the row's cap when it sets one, else the top-level inventory_limit; both are engine units.
    int64_t cap_units = row_cap_at(config, minute_of_day);
    if (cap_units <= 0) cap_units = config.inventory_limit;
    if (cap_units <= 0 || upc <= 0.0) return 0;
    return static_cast<int64_t>(std::llround(static_cast<double>(cap_units) / upc));
}

double hot_config_opening_clip_usd(const EffectiveHotConfig& config, int minute_of_day, double mark, double ct_val,
                                   double upc, uint64_t fallback_clip_units, double& headroom_usd)
{
    headroom_usd = 0.0;
    if (!(mark > 0.0) || !(ct_val > 0.0)) return 0.0;
    headroom_usd = 0.5 * mark * ct_val;
    double clip_contracts = 0.0;
    if (config.target_notional_usd > 0.0 && config.usd_cap_k >= 0.0)
    {
        // The target-notional clip, rounded to whole contracts; mirrors `check_params.invariants`' wall rule.
        clip_contracts = std::round(config.target_notional_usd / (mark * ct_val));
    }
    else
    {
        uint64_t units = row_clip_at(config, minute_of_day);
        if (units == 0) units = fallback_clip_units;
        if (upc > 0.0) clip_contracts = static_cast<double>(units) / upc;
    }
    if (!(clip_contracts > 0.0)) return 0.0;
    return clip_contracts * mark * ct_val;
}
