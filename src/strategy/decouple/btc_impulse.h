#pragma once

// V2 carry H2 (replay-only, default off): causal external BTC-impulse windows for a passive ask micro-lift.
//
// The impulse is external to the quoted instrument: BTC-USDT-SWAP perp trade prints sampled at 1 s (forward-filled),
// passed as a CSV `ts_ms,price` (sorted; produced by V2/scripts/carry_h2_* from OKX BTC trade files). At a view time
// `now` the state advances only bars whose venue timestamp + latency_ms <= now, so no future bar is visible (causal).
// For each eligible bar t: r5 = p(t)/p(t-window) - 1, r1 = p(t)/p(t-confirm) - 1. A trigger is an up-impulse
// (r5 >= move_bps and r1 >= confirm_bps), a down-impulse (mirror), or both; events respect cooldown_ms from the last
// event, and an event at t opens the window [t + latency_ms, t + latency_ms + ttl_ms). `always` is the blanket-stop
// control (every view is an active window; no file needed). The strategy applies `lift` (adding-side ask target moves
// away by lift_ticks) or `withdraw` (ask quotes are dropped and the side cancelled) -- passive only, zero taker.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace btc_impulse
{

struct Config
{
    std::string file;
    std::string action{"off"};   // off | lift | withdraw
    std::string trigger{"up"};   // up | down | both
    double move_bps{10.0};
    double confirm_bps{3.0};
    int64_t window_ms{5000};
    int64_t confirm_ms{1000};
    int64_t ttl_ms{30000};
    int64_t cooldown_ms{60000};
    int64_t latency_ms{250};
    double lift_ticks{2.0};
    bool always{false};          // blanket-stop control: treat every view as an active window

    bool armed() const { return action == "lift" || action == "withdraw"; }
};

class State
{
   public:
    const Config& config() const { return cfg_; }

    // Load the impulse series (header optional: `ts,price`; other columns ignored). Sets ok=false and error on failure;
    // a failed configure disarms the action so a broken input cannot trade silently.
    void configure(const Config& cfg, bool& ok, std::string& error)
    {
        cfg_ = cfg;
        ok = true;
        error.clear();
        rows_.clear();
        next_ = 0;
        active_until_ = 0;
        last_event_ = 0;
        events_ = 0;
        if (!cfg_.armed()) return;
        if (cfg_.always) return;
        if (cfg_.file.empty())
        {
            error = "--btc-impulse-action needs --btc-impulse-file=FILE (or --btc-impulse-always for the blanket control)";
            ok = false;
            cfg_.action = "off";
            return;
        }
        std::ifstream in(cfg_.file);
        if (!in)
        {
            error = "cannot open --btc-impulse-file: " + cfg_.file;
            ok = false;
            cfg_.action = "off";
            return;
        }
        std::string line;
        while (std::getline(in, line))
        {
            if (line.empty() || line[0] == '#') continue;
            if (line.find_first_of("0123456789") == std::string::npos) continue;
            std::stringstream ss(line);
            std::string a, b;
            if (!std::getline(ss, a, ',') || !std::getline(ss, b, ',')) continue;
            try
            {
                const uint64_t ts = static_cast<uint64_t>(std::stoll(a));
                const double px = std::stod(b);
                if (px > 0.0) rows_.emplace_back(ts, px);
            }
            catch (...)
            {
                continue;
            }
        }
        std::sort(rows_.begin(), rows_.end());
        if (rows_.size() < 6)
        {
            error = "--btc-impulse-file has fewer than 6 usable prices: " + cfg_.file;
            ok = false;
            cfg_.action = "off";
            return;
        }
    }

    // Advance causally to `now` (ms) and return whether the view is inside an active impulse window.
    bool advance(uint64_t now)
    {
        if (!cfg_.armed()) return false;
        if (cfg_.always) return true;
        const uint64_t latency = static_cast<uint64_t>(std::max<int64_t>(0, cfg_.latency_ms));
        const uint64_t ttl = static_cast<uint64_t>(std::max<int64_t>(0, cfg_.ttl_ms));
        const uint64_t cooldown = static_cast<uint64_t>(std::max<int64_t>(0, cfg_.cooldown_ms));
        const uint64_t window = static_cast<uint64_t>(std::max<int64_t>(1, cfg_.window_ms));
        const uint64_t confirm = static_cast<uint64_t>(std::max<int64_t>(1, cfg_.confirm_ms));
        while (next_ < rows_.size() && rows_[next_].first + latency <= now)
        {
            const uint64_t t = rows_[next_].first;
            const double p = rows_[next_].second;
            const double p5 = price_at(t > window ? t - window : 0);
            const double p1 = price_at(t > confirm ? t - confirm : 0);
            if (p5 > 0.0 && p1 > 0.0)
            {
                const double r5 = (p / p5 - 1.0) * 1e4;
                const double r1 = (p / p1 - 1.0) * 1e4;
                bool trig = false;
                if (cfg_.trigger == "up")
                    trig = r5 >= cfg_.move_bps && r1 >= cfg_.confirm_bps;
                else if (cfg_.trigger == "down")
                    trig = r5 <= -cfg_.move_bps && r1 <= -cfg_.confirm_bps;
                else
                    trig = (r5 >= cfg_.move_bps && r1 >= cfg_.confirm_bps) ||
                           (r5 <= -cfg_.move_bps && r1 <= -cfg_.confirm_bps);
                if (trig && (events_ == 0 || t >= last_event_ + cooldown))
                {
                    last_event_ = t;
                    active_until_ = std::max(active_until_, t + latency + ttl);
                    ++events_;
                }
            }
            ++next_;
        }
        return now < active_until_;
    }

    uint64_t events() const { return events_; }
    uint64_t active_until() const { return active_until_; }

   private:
    // Last price at or before t among the rows already consumed (next_ is the current row's index).
    double price_at(uint64_t t) const
    {
        if (next_ == 0) return 0.0;
        auto it = std::upper_bound(rows_.begin(), rows_.begin() + static_cast<std::ptrdiff_t>(next_), t,
                                   [](uint64_t v, const std::pair<uint64_t, double>& r) { return v < r.first; });
        if (it == rows_.begin()) return 0.0;
        --it;
        return it->second;
    }

    Config cfg_;
    std::vector<std::pair<uint64_t, double>> rows_;
    size_t next_{0};
    uint64_t active_until_{0};
    uint64_t last_event_{0};
    uint64_t events_{0};
};

}  // namespace btc_impulse
