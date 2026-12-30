#include "app/schedule_sidecar.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <unordered_map>
#include <vector>

#include "app/app_config.h"
#include "app/regime_schedule.h"
#include "lines/venue_auth.h"

namespace
{
// A sidecar is a few hundred bytes; anything past this is refused before parsing rather than read into memory.
constexpr std::size_t kMaxReloadBytes = 64 * 1024;

const std::vector<std::string> kEnvelopeKeys = {"version",   "at",          "source",    "intent",
                                                "owner_go",  "apply",       "config_hash", "schedule_hash"};
const std::vector<std::string> kTableKeys = {"rows", "schedule", "mode"};
const std::vector<std::string> kHotKeys = {"target_notional_usd",    "usd_cap_k",
                                           "usd_cap_stop_mult",      "usd_cap_exposure_mult",
                                           "kill_switch_loss_usd",   "max_exposure_usd",
                                           "inventory_limit",        "refresh_price_bps",
                                           "refresh_price_ticks",    "as_skew_bps",
                                           "skew_limit",             "linear_skew_off",
                                           "as_skew_steady",         "as_skew_vol_scale_ref_bps",
                                           "as_skew_inward_round"};

bool contains(const std::vector<std::string>& keys, const std::string& key)
{
    return std::find(keys.begin(), keys.end(), key) != keys.end();
}

// A key that exists only in the v2 format: its presence in a file without `version=2` is a refusal, never a v1
// ignore, so a v2 file with a typo in `version=` cannot silently degrade to a schedule-only reload.
bool is_v2_marker(const std::string& key)
{
    if (key == "version" || key == "at" || key == "source" || key == "intent" || key == "owner_go" ||
        key == "config_hash" || key == "schedule_hash" || key == "mode")
        return true;
    return contains(kHotKeys, key);
}

bool is_hex64(const std::string& text)
{
    if (text.size() != 64) return false;
    for (const char c : text)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

bool parse_double_strict(const std::string& text, double& value)
{
    if (text.empty()) return false;
    char* end = nullptr;
    const double parsed = std::strtod(text.c_str(), &end);
    if (end == text.c_str() || *end != '\0') return false;
    if (!std::isfinite(parsed)) return false;
    value = parsed;
    return true;
}

bool parse_i64_strict(const std::string& text, int64_t& value)
{
    if (text.empty()) return false;
    std::size_t i = 0;
    if (text[0] == '-') i = 1;
    if (i >= text.size()) return false;
    for (std::size_t j = i; j < text.size(); ++j)
        if (!std::isdigit(static_cast<unsigned char>(text[j]))) return false;
    try
    {
        value = std::stoll(text);
    }
    catch (const std::exception&)
    {
        return false;
    }
    return true;
}

bool parse_u64_strict(const std::string& text, uint64_t& value)
{
    if (text.empty()) return false;
    for (const char c : text)
        if (!std::isdigit(static_cast<unsigned char>(c))) return false;
    try
    {
        value = std::stoull(text);
    }
    catch (const std::exception&)
    {
        return false;
    }
    return true;
}

bool parse_bool_strict(const std::string& text, bool& value)
{
    if (text == "true")
    {
        value = true;
        return true;
    }
    if (text == "false")
    {
        value = false;
        return true;
    }
    return false;
}

std::string number_text(double value)
{
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%.10g", value);
    return buffer;
}

std::string short_hash(const std::string& hash) { return hash.empty() ? "-" : hash.substr(0, 12); }

// The v1 parser: the legacy behaviour exactly (last `schedule=`/`hash=`/`rows=` wins, `apply=now`, other lines
// ignored, only a missing/empty schedule is a failure). Kept beside the v2 parser so the two cannot drift silently.
bool parse_v1(const std::string& text, const std::string& origin, ReloadSidecar& out, std::string& error)
{
    out.version = 1;
    bool have_schedule = false;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line))
    {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("schedule=", 0) == 0)
        {
            out.serialized = line.substr(9);
            have_schedule = true;
        }
        else if (line.rfind("hash=", 0) == 0)
        {
            out.hash = line.substr(5);
        }
        else if (line.rfind("apply=", 0) == 0)
        {
            out.apply_now = line.substr(6) == "now";
        }
        else if (line.rfind("rows=", 0) == 0)
        {
            try
            {
                out.rows = std::stoi(line.substr(5));
            }
            catch (const std::exception&)
            {
                out.rows = 0;
            }
        }
    }
    if (!have_schedule || out.serialized.empty())
    {
        error = "schedule_sidecar: " + origin + " carries no schedule= line";
        return false;
    }
    return true;
}

bool parse_v2(const std::string& text, const std::string& origin, const std::set<std::string>& seen,
              ReloadSidecar& out, std::string& error)
{
    auto missing_keys = [&](const std::vector<std::string>& keys)
    {
        for (const auto& key : keys)
            if (seen.count(key) == 0) return key;
        return std::string();
    };
    for (const std::vector<std::string>* group : {&kEnvelopeKeys, &kTableKeys, &kHotKeys})
        if (const std::string missing = missing_keys(*group); !missing.empty())
        {
            error = "missing-key:" + missing;
            return false;
        }

    EffectiveHotConfig hot;
    std::string version;
    std::string mode;
    std::string apply;
    std::string at;
    std::string rows_text;
    std::string schedule;
    std::string config_hash;
    std::string schedule_hash;

    std::unordered_map<std::string, std::string> values;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line))
    {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        const std::size_t eq = line.find('=');
        // A malformed line already failed in the dispatcher; this guard keeps the parser safe on its own.
        if (eq == std::string::npos || eq == 0)
        {
            error = "malformed-line:" + line;
            return false;
        }
        values[line.substr(0, eq)] = line.substr(eq + 1);
    }
    auto need = [&](const char* key) -> const std::string& { return values.at(key); };
    auto number = [&](const char* key, double& field) -> bool
    {
        if (!parse_double_strict(need(key), field))
        {
            error = std::string("bad-number:") + key + "=" + need(key);
            return false;
        }
        return true;
    };
    auto integer = [&](const char* key, int64_t& field) -> bool
    {
        if (!parse_i64_strict(need(key), field))
        {
            error = std::string("bad-integer:") + key + "=" + need(key);
            return false;
        }
        return true;
    };
    auto unsigned_integer = [&](const char* key, uint64_t& field) -> bool
    {
        if (!parse_u64_strict(need(key), field))
        {
            error = std::string("bad-integer:") + key + "=" + need(key);
            return false;
        }
        return true;
    };
    auto boolean = [&](const char* key, bool& field) -> bool
    {
        if (!parse_bool_strict(need(key), field))
        {
            error = std::string("bad-boolean:") + key + "=" + need(key);
            return false;
        }
        return true;
    };

    version = need("version");
    if (version != "2")
    {
        error = "bad-version:" + version;
        return false;
    }
    mode = need("mode");
    if (mode == "standby")
    {
        error = "standby-not-hot-use-drain-or-boundary";
        return false;
    }
    if (mode != "schedule" && mode != "active" && mode != "drain")
    {
        error = "bad-mode:" + mode;
        return false;
    }
    apply = need("apply");
    if (apply != "now" && apply != "boundary")
    {
        error = "bad-apply:" + apply;
        return false;
    }
    hot.source = need("source");
    if (hot.source != "operator" && hot.source != "patrol" && hot.source != "test")
    {
        error = "bad-source:" + hot.source;
        return false;
    }
    hot.intent = need("intent");
    if (hot.intent != "resize" && hot.intent != "mode" && hot.intent != "quote" && hot.intent != "rollback" &&
        hot.intent != "none")
    {
        error = "bad-intent:" + hot.intent;
        return false;
    }
    hot.owner_go = need("owner_go");
    at = need("at");
    if (!parse_utc_iso_ms(at, hot.at_ms) || hot.at_ms <= 0)
    {
        // Epoch 0 is not a reload instant: it would make `has_last_reload` false and disable the monotonic staleness
        // check, letting the same sidecar re-apply on every HUP. Refuse it like any other malformed `at`.
        error = "bad-at:" + at;
        return false;
    }
    hot.at = at;
    hot.mode = mode;
    hot.apply_now = apply == "now";
    schedule = need("schedule");
    if (schedule.empty())
    {
        error = "empty-schedule";
        return false;
    }
    hot.schedule = schedule;
    rows_text = need("rows");
    int64_t rows_value = 0;
    if (!parse_i64_strict(rows_text, rows_value) || rows_value < 0)
    {
        error = "bad-rows:" + rows_text;
        return false;
    }
    config_hash = need("config_hash");
    schedule_hash = need("schedule_hash");
    if (!is_hex64(config_hash))
    {
        error = "bad-config-hash";
        return false;
    }
    if (!is_hex64(schedule_hash))
    {
        error = "bad-schedule-hash";
        return false;
    }
    hot.config_hash = config_hash;
    hot.schedule_hash = schedule_hash;

    if (!number("target_notional_usd", hot.target_notional_usd)) return false;
    if (!number("usd_cap_k", hot.usd_cap_k)) return false;
    if (!number("usd_cap_stop_mult", hot.usd_cap_stop_mult)) return false;
    if (!number("usd_cap_exposure_mult", hot.usd_cap_exposure_mult)) return false;
    if (!number("kill_switch_loss_usd", hot.kill_switch_loss_usd)) return false;
    if (!number("max_exposure_usd", hot.max_exposure_usd)) return false;
    if (!integer("inventory_limit", hot.inventory_limit)) return false;
    if (!number("refresh_price_bps", hot.refresh_price_bps)) return false;
    if (!unsigned_integer("refresh_price_ticks", hot.refresh_price_ticks)) return false;
    if (!number("as_skew_bps", hot.as_skew_bps)) return false;
    if (!integer("skew_limit", hot.skew_limit)) return false;
    if (!boolean("linear_skew_off", hot.linear_skew_off)) return false;
    if (!boolean("as_skew_steady", hot.as_skew_steady)) return false;
    if (!number("as_skew_vol_scale_ref_bps", hot.as_skew_vol_scale_ref_bps)) return false;
    if (!boolean("as_skew_inward_round", hot.as_skew_inward_round)) return false;

    std::vector<ScheduleRow> parsed_rows;
    std::string schedule_error;
    if (!parse_schedule(schedule, parsed_rows, schedule_error))
    {
        error = "bad-schedule:" + schedule_error;
        return false;
    }
    if (rows_value != static_cast<int64_t>(parsed_rows.size()))
    {
        error = "rows-mismatch:declared=" + std::to_string(rows_value) +
                " parsed=" + std::to_string(parsed_rows.size());
        return false;
    }
    hot.schedule_rows = static_cast<int>(parsed_rows.size());
    if (venue_auth::sha256_hex(schedule) != schedule_hash)
    {
        error = "schedule-hash-mismatch";
        return false;
    }
    if (hot_config_hash(hot) != config_hash)
    {
        error = "config-hash-mismatch";
        return false;
    }

    out.version = 2;
    out.serialized = schedule;
    out.hash = schedule_hash;
    out.rows = hot.schedule_rows;
    out.apply_now = hot.apply_now;
    out.hot = std::move(hot);
    return true;
}
}  // namespace

bool read_schedule_sidecar(const std::string& path, std::string& serialized, std::string& hash, int& rows,
                           bool& apply_now, std::string& error)
{
    apply_now = false;
    std::ifstream in(path);
    if (!in)
    {
        error = "schedule_sidecar: cannot open " + path;
        return false;
    }
    std::string line;
    bool have_schedule = false;
    while (std::getline(in, line))
    {
        if (line.rfind("schedule=", 0) == 0)
        {
            serialized = line.substr(9);
            have_schedule = true;
        }
        else if (line.rfind("hash=", 0) == 0)
        {
            hash = line.substr(5);
        }
        else if (line.rfind("apply=", 0) == 0)
        {
            apply_now = line.substr(6) == "now";
        }
        else if (line.rfind("rows=", 0) == 0)
        {
            try
            {
                rows = std::stoi(line.substr(5));
            }
            catch (const std::exception&)
            {
                rows = 0;
            }
        }
    }
    if (!have_schedule || serialized.empty())
    {
        error = "schedule_sidecar: " + path + " carries no schedule= line";
        return false;
    }
    return true;
}

bool write_schedule_sidecar(const std::string& path, const std::string& serialized, const std::string& hash, int rows,
                            std::string& error)
{
    const std::filesystem::path target(path);
    std::error_code code;
    std::filesystem::create_directories(target.parent_path(), code);
    const std::filesystem::path staging = target.string() + ".tmp";
    {
        std::ofstream out(staging, std::ios::trunc);
        if (!out)
        {
            error = "schedule_sidecar: cannot open " + staging.string();
            return false;
        }
        out << "# written by live_config.py --write-schedule\n"
            << "hash=" << hash << "\n"
            << "rows=" << rows << "\n"
            << "schedule=" << serialized << "\n";
    }
    std::filesystem::rename(staging, target, code);
    if (code)
    {
        error = "schedule_sidecar: cannot rename " + staging.string() + ": " + code.message();
        return false;
    }
    return true;
}

bool parse_utc_iso_ms(const std::string& text, int64_t& ms)
{
    // `YYYY-MM-DDTHH:MM:SSZ` only: the reader writes one shape and the engine compares instants, so a local offset
    // or a fractional second is a refusal rather than an ambiguity.
    if (text.size() != 20) return false;
    if (text[4] != '-' || text[7] != '-' || text[10] != 'T' || text[13] != ':' || text[16] != ':' || text[19] != 'Z')
        return false;
    auto digits = [&](std::size_t start, std::size_t length, int& value) -> bool
    {
        if (start + length > text.size()) return false;
        int parsed = 0;
        for (std::size_t i = start; i < start + length; ++i)
        {
            const char c = text[i];
            if (c < '0' || c > '9') return false;
            parsed = parsed * 10 + (c - '0');
        }
        value = parsed;
        return true;
    };
    int year, month, day, hour, minute, second;
    if (!digits(0, 4, year) || !digits(5, 2, month) || !digits(8, 2, day) || !digits(11, 2, hour) ||
        !digits(14, 2, minute) || !digits(17, 2, second))
        return false;
    if (year < 1970 || month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 || minute > 59 || second > 59)
        return false;
    static const int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    const int max_day = month == 2 && leap ? 29 : kDays[month - 1];
    if (day > max_day) return false;
    std::tm parted{};
    parted.tm_year = year - 1900;
    parted.tm_mon = month - 1;
    parted.tm_mday = day;
    parted.tm_hour = hour;
    parted.tm_min = minute;
    parted.tm_sec = second;
    const std::time_t seconds = ::timegm(&parted);
    if (seconds == static_cast<std::time_t>(-1)) return false;
    ms = static_cast<int64_t>(seconds) * 1000;
    return true;
}

bool parse_reload_sidecar(const std::string& text, const std::string& origin, ReloadSidecar& out, std::string& error)
{
    out = ReloadSidecar{};
    if (text.find('\0') != std::string::npos)
    {
        error = "nul-byte-in-sidecar";
        return false;
    }
    // First pass: collect the key set so the format can be decided before any value is interpreted. Malformed lines
    // and duplicates are only refusals in v2; the v1 parser keeps its legacy behaviour (unknown lines ignored, last
    // value wins) so the patrol's and legacy operator's files are accepted exactly as before.
    std::set<std::string> seen;
    std::string malformed_line;
    std::string duplicate_key;
    bool v2_marker = false;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line))
    {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos || eq == 0)
        {
            if (malformed_line.empty()) malformed_line = line;
            continue;
        }
        const std::string key = line.substr(0, eq);
        if (seen.count(key) != 0)
        {
            if (duplicate_key.empty()) duplicate_key = key;
            continue;
        }
        seen.insert(key);
        if (is_v2_marker(key)) v2_marker = true;
    }
    if (!v2_marker) return parse_v1(text, origin, out, error);
    if (!malformed_line.empty())
    {
        error = "malformed-line:" + malformed_line;
        return false;
    }
    if (!duplicate_key.empty())
    {
        error = "duplicate-key:" + duplicate_key;
        return false;
    }
    if (seen.count("version") == 0)
    {
        // A v2-only key without `version=`: refuse rather than fall back to v1 (the typo-in-version safety rule).
        for (const auto& key : seen)
            if (is_v2_marker(key))
            {
                error = "v2-key-without-version:" + key;
                return false;
            }
    }
    // Unknown keys are refused in v2 so a misspelt hot key cannot be dropped as if it were a v1 comment.
    for (const auto& key : seen)
        if (!contains(kEnvelopeKeys, key) && !contains(kTableKeys, key) && !contains(kHotKeys, key))
        {
            error = "unknown-key:" + key;
            return false;
        }
    if (!parse_v2(text, origin, seen, out, error)) return false;
    return validate_hot_sidecar(out, error);
}

bool read_reload_sidecar(const std::string& path, ReloadSidecar& out, std::string& error)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        error = "cannot-open:" + path;
        return false;
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    const std::string text = buffer.str();
    if (text.size() > kMaxReloadBytes)
    {
        error = "oversized-sidecar:bytes=" + std::to_string(text.size()) + " cap=" + std::to_string(kMaxReloadBytes);
        return false;
    }
    return parse_reload_sidecar(text, path, out, error);
}

bool validate_hot_sidecar(const ReloadSidecar& sidecar, std::string& error)
{
    const EffectiveHotConfig& c = sidecar.hot;
    if (!(c.usd_cap_stop_mult > 0.0))
    {
        error = "bad-usd-cap-stop-mult:" + number_text(c.usd_cap_stop_mult);
        return false;
    }
    if (!(c.usd_cap_exposure_mult > 0.0))
    {
        error = "bad-usd-cap-exposure-mult:" + number_text(c.usd_cap_exposure_mult);
        return false;
    }
    if (c.target_notional_usd < 0.0 || c.usd_cap_k < 0.0 || c.kill_switch_loss_usd < 0.0 || c.max_exposure_usd < 0.0 ||
        c.inventory_limit < 0 || c.refresh_price_bps < 0.0 || c.as_skew_bps < 0.0 || c.skew_limit < 0 ||
        c.as_skew_vol_scale_ref_bps < 0.0)
    {
        error = "negative-hot-field";
        return false;
    }
    const bool bps_ruler = c.refresh_price_bps > 0.0;
    const bool ticks_ruler = c.refresh_price_ticks > 0;
    if (bps_ruler && ticks_ruler)
    {
        error = "refresh-bps-and-ticks-are-one-ruler";
        return false;
    }
    if (!bps_ruler && !ticks_ruler)
    {
        error = "refresh-ruler-missing";
        return false;
    }
    if (c.usd_cap_k > 0.0)
    {
        if (!(c.target_notional_usd > 0.0))
        {
            error = "usd-cap-needs-target-notional";
            return false;
        }
        const double l_max_usd = c.usd_cap_k * c.target_notional_usd;
        const double want_stop = c.usd_cap_stop_mult * l_max_usd;
        const double want_exposure = c.usd_cap_exposure_mult * l_max_usd;
        if (std::abs(c.kill_switch_loss_usd - want_stop) > 0.01)
        {
            error = "kill-switch-loss-usd-disagrees-with-envelope:got=" + number_text(c.kill_switch_loss_usd) +
                    " want=" + number_text(want_stop);
            return false;
        }
        if (std::abs(c.max_exposure_usd - want_exposure) > 0.01)
        {
            error = "max-exposure-usd-disagrees-with-envelope:got=" + number_text(c.max_exposure_usd) +
                    " want=" + number_text(want_exposure);
            return false;
        }
        if (c.inventory_limit != 0)
        {
            error = "inventory-limit-under-usd-cap:" + std::to_string(c.inventory_limit);
            return false;
        }
    }
    else
    {
        std::vector<ScheduleRow> rows;
        std::string schedule_error;
        if (!parse_schedule(c.schedule, rows, schedule_error))
        {
            error = "bad-schedule:" + schedule_error;
            return false;
        }
        bool row_cap = false;
        for (const auto& row : rows)
            if (row.inventory_limit > 0) row_cap = true;
        if (c.inventory_limit <= 0 && !row_cap)
        {
            error = "no-position-cap:usd_cap_k=0 and inventory_limit=0 with no schedule row cap";
            return false;
        }
    }
    return true;
}

bool upsize_authorized(const ReloadSidecar& sidecar, const EffectiveHotConfig& current, std::string& error)
{
    if (!hot_config_is_upsize(current, sidecar.hot)) return true;
    std::vector<std::string> fields;
    if (sidecar.hot.target_notional_usd > current.target_notional_usd + 1e-12)
        fields.push_back("target_notional_usd");
    if (sidecar.hot.usd_cap_k > current.usd_cap_k + 1e-12) fields.push_back("usd_cap_k");
    if (sidecar.hot.kill_switch_loss_usd > current.kill_switch_loss_usd + 1e-12) fields.push_back("kill_switch_loss_usd");
    if (sidecar.hot.max_exposure_usd > current.max_exposure_usd + 1e-12) fields.push_back("max_exposure_usd");
    if (sidecar.hot.inventory_limit > current.inventory_limit) fields.push_back("inventory_limit");
    if (sidecar.hot.owner_go.empty())
    {
        error = "upsize-needs-owner-go:";
        for (std::size_t i = 0; i < fields.size(); ++i)
        {
            if (i > 0) error += ",";
            error += fields[i];
        }
        return false;
    }
    if (sidecar.hot.source != "operator")
    {
        error = "upsize-needs-operator-source:source=" + sidecar.hot.source;
        return false;
    }
    return true;
}

bool validate_hot_transition(const ReloadSidecar& sidecar, const ReloadTransitionContext& context, std::string& error)
{
    const EffectiveHotConfig& next = sidecar.hot;
    if (context.has_last_reload && next.at_ms <= context.last_reload_at_ms)
    {
        error = "stale-sidecar:at=" + next.at + " <= last_reload_ms=" + std::to_string(context.last_reload_at_ms);
        return false;
    }
    if (context.current.kill_switch_loss_usd > 0.0 && next.kill_switch_loss_usd <= 0.0)
    {
        error = "cannot-disable-kill-switch";
        return false;
    }
    if (context.current.max_exposure_usd > 0.0 && next.max_exposure_usd <= 0.0)
    {
        error = "cannot-disable-max-exposure";
        return false;
    }
    if (context.current.usd_cap_k > 0.0 && next.usd_cap_k <= 0.0)
    {
        error = "cannot-disable-usd-cap";
        return false;
    }
    if (!upsize_authorized(sidecar, context.current, error)) return false;
    if (context.wall_usd > 0.0)
    {
        if (context.mark > 0.0 && context.ct_val > 0.0 && context.upc > 0.0)
        {
            double headroom = 0.0;
            const double clip = hot_config_opening_clip_usd(next, context.minute_of_day, context.mark, context.ct_val,
                                                            context.upc, context.fallback_clip_units, headroom);
            if (clip > 0.0 && clip + headroom > context.wall_usd + 1e-9)
            {
                error = "clip-over-wall:clip_usd=" + number_text(clip) + " headroom=" + number_text(headroom) +
                        " wall=" + number_text(context.wall_usd);
                return false;
            }
        }
        else if (next.target_notional_usd > context.wall_usd + 1e-9)
        {
            // No mark yet: the target notional is the clip's own notional floor, so a target above the wall is a
            // violation independently of price and contract size (the engine re-checks exactly on the first view).
            error = "clip-over-wall:target_notional_usd=" + number_text(next.target_notional_usd) +
                    " wall=" + number_text(context.wall_usd);
            return false;
        }
    }
    return true;
}

std::string serialize_reload_sidecar(const EffectiveHotConfig& hot)
{
    std::string out;
    out += "# written by live_config.py --write-reload\n";
    out += "version=2\n";
    out += "at=" + hot.at + "\n";
    out += "source=" + (hot.source.empty() ? std::string("operator") : hot.source) + "\n";
    out += "intent=" + (hot.intent.empty() ? std::string("none") : hot.intent) + "\n";
    out += "owner_go=" + hot.owner_go + "\n";
    out += "apply=" + (hot.apply_now ? std::string("now") : std::string("boundary")) + "\n";
    out += "config_hash=" + hot.config_hash + "\n";
    out += "schedule_hash=" + hot.schedule_hash + "\n";
    out += hot_canonical_payload(hot);
    return out;
}

bool write_reload_sidecar(const std::string& path, const EffectiveHotConfig& hot, std::string& error)
{
    EffectiveHotConfig copy = hot;
    if (copy.schedule_hash.empty() && !copy.schedule.empty())
        copy.schedule_hash = venue_auth::sha256_hex(copy.schedule);
    if (copy.config_hash.empty()) copy.config_hash = hot_config_hash(copy);
    const std::filesystem::path target(path);
    std::error_code code;
    std::filesystem::create_directories(target.parent_path(), code);
    const std::filesystem::path staging = target.string() + ".tmp";
    {
        std::ofstream out(staging, std::ios::trunc);
        if (!out)
        {
            error = "schedule_sidecar: cannot open " + staging.string();
            return false;
        }
        out << serialize_reload_sidecar(copy);
    }
    std::filesystem::rename(staging, target, code);
    if (code)
    {
        error = "schedule_sidecar: cannot rename " + staging.string() + ": " + code.message();
        return false;
    }
    return true;
}
