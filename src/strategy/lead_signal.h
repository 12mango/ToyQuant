#pragma once

// V2 Fair Price, Module 1: the cross-venue lead signal and the blended fair price, replay-only.
//
//   P_fair = (1 - w_ext) * P_OKX + w_ext * P_ext_lead
//
// Two actions share this state (the owner's Module 1):
//   * fair_center  (`--lead-mode=fair_center`): the quote centre is the blended fair; w_ext = 0 is the exact base path.
//   * lead_freeze  (`--lead-mode=freeze`):    a Binance mid move of >= move_bps over window_ms freezes the side the
//                                             move would run over (up -> asks, down -> bids) for cooldown_ms; the
//                                             freeze begins after the cancel-effective delay `offset_ms + rtt_ms`.
//   * both         (`--lead-mode=both`):      freeze and blend together.
// `w_ext = 0` (and `mode = off`) take the base path with no extra arithmetic: the bit-identical regression arm.
//
// Time model (no look-ahead, one clock):
//   * tape rows carry the *Binance* event time `ts_ms`; the engine clock is the OKX event time (view.ts).
//   * a row takes effect at `ts_ms + offset_ms + rtt_ms`, i.e. after the venue-clock offset and the cancel-effective
//     delay (the measured ~110-160 ms floor: 130 ms default).  `advance_to(now)` processes exactly the rows whose
//     effective time is <= now, so a decision at OKX time `now` cannot see a Binance row that would arrive later.
//   * the external price seen at `now` is the mid of the latest row that took effect at or before `now`; it is ignored
//     (the blend falls back to P_OKX) when older than `max_age_ms`, i.e. the external book has gone quiet.
//   * a freeze started by a row that takes effect at `t_eff` lasts until `t_eff + cooldown_ms`; a new trigger only
//     extends an existing freeze, never shortens it.
//
// The signal is the Binance `bookTicker` mid (true BBO, no bid-ask bounce): a trade-print trigger is 150 ms older by
// publication and mean-reverts on the spread (Phase 0/1: trade-price 500 ms moves reverse, OKX follows 0.2-1.4 bps).
// A tape with no `bookTicker` rows therefore never triggers; `aggTrade` rows are accepted and ignored.
//
// Header-only so the unit test, the strategy and the future replay driver share one implementation.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <fstream>
#include <istream>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace toyquant::lead
{

enum class Mode
{
    Off,
    Freeze,
    FairCenter,
    Both,
};

inline Mode mode_from_string(std::string_view text)
{
    if (text == "freeze" || text == "a") return Mode::Freeze;
    if (text == "fair_center" || text == "fair" || text == "center" || text == "b") return Mode::FairCenter;
    if (text == "both" || text == "ab") return Mode::Both;
    return Mode::Off;
}

inline const char* mode_name(Mode mode)
{
    switch (mode)
    {
        case Mode::Freeze: return "freeze";
        case Mode::FairCenter: return "fair_center";
        case Mode::Both: return "both";
        case Mode::Off: break;
    }
    return "off";
}

struct Config
{
    Mode mode{Mode::Off};
    std::string tape_path;
    // Binance symbol to keep from the tape; empty accepts every bookTicker row. A match is exact or a substring
    // ("AIXBT" matches "AIXBTUSDT"), case-insensitive.
    std::string symbol;
    // Blend weight of the external lead in P_fair; 0 leaves the base path untouched. Only fair_center/both use it.
    double w_ext{0.0};
    // External-jump trigger: |500 ms mid return| >= move_bps. Only freeze/both use it.
    double move_bps{10.0};
    uint64_t window_ms{500};
    uint64_t cooldown_ms{1000};
    // Delay from the Binance event to the engine's decision: venue offset (OKX clock - Binance clock) + the
    // Binance-to-engine arrival leg. The engine's own cancel latency is added on top of this when a freeze is
    // enacted, so the 110-160 ms cancel-effective floor is `rtt_ms` (10-60) + the run's cancel latency (100 ms live).
    int64_t offset_ms{0};
    uint64_t rtt_ms{30};
    // The external mid older than this (in effective/engine time) is not blended.
    uint64_t max_age_ms{3000};

    bool freeze_enabled() const { return mode == Mode::Freeze || mode == Mode::Both; }
    bool fair_enabled() const { return mode == Mode::FairCenter || mode == Mode::Both; }
    bool any() const { return mode != Mode::Off; }
    int64_t delay_ms() const { return offset_ms + static_cast<int64_t>(rtt_ms); }
};

struct TapeRow
{
    uint64_t ts{0};   // Binance event time, ms
    double mid{0.0};  // (bid + ask) / 2 from the bookTicker row
};

// The aligned 12-column Phase-1 lead tape: ts_ms,venue,symbol,kind,bid,ask,bid_sz,ask_sz,last,size,aggressor,recv_ms.
// A header row is expected; columns are found by name so an 11-column (no recv_ms) tape parses too. Only
// bookTicker rows with a positive bid and ask become TapeRows; the result is sorted by ts (stable).
class LeadTape
{
   public:
    static bool parse(std::istream& in, const std::string& symbol_filter, LeadTape& out, std::string* error)
    {
        out.rows_.clear();
        std::string line;
        if (!std::getline(in, line))
        {
            if (error != nullptr) *error = "empty tape";
            return false;
        }
        std::vector<std::string> header;
        split_csv(line, header);
        int c_ts = find_col(header, "ts_ms");
        int c_sym = find_col(header, "symbol");
        int c_kind = find_col(header, "kind");
        int c_bid = find_col(header, "bid");
        int c_ask = find_col(header, "ask");
        if (c_ts < 0 || c_kind < 0 || c_bid < 0 || c_ask < 0)
        {
            if (error != nullptr) *error = "tape header must name ts_ms, kind, bid and ask";
            return false;
        }
        std::string want = upper(symbol_filter);
        std::uint64_t last_ts = 0;
        bool sorted = true;
        size_t row_no = 1;
        while (std::getline(in, line))
        {
            ++row_no;
            if (line.empty() || line == "\r") continue;
            std::vector<std::string> cols;
            split_csv(line, cols);
            const auto at = [&cols](int i) -> std::string_view
            {
                return (i >= 0 && static_cast<size_t>(i) < cols.size()) ? std::string_view(cols[i]) : std::string_view();
            };
            if (upper(std::string(at(c_kind))) != "BOOKTICKER") continue;
            if (!want.empty())
            {
                const std::string sym = upper(std::string(at(c_sym)));
                if (sym != want && sym.find(want) == std::string::npos) continue;
            }
            double bid = 0.0;
            double ask = 0.0;
            if (!parse_double(at(c_bid), bid) || !parse_double(at(c_ask), ask) || !(bid > 0.0) || !(ask > 0.0)) continue;
            TapeRow row;
            if (!parse_uint(at(c_ts), row.ts)) continue;
            row.mid = (bid + ask) / 2.0;
            if (!(row.mid > 0.0) || !std::isfinite(row.mid)) continue;
            if (row.ts < last_ts) sorted = false;
            last_ts = row.ts;
            out.rows_.push_back(row);
        }
        if (!sorted)
            std::stable_sort(out.rows_.begin(), out.rows_.end(),
                             [](const TapeRow& a, const TapeRow& b) { return a.ts < b.ts; });
        if (out.rows_.empty() && error != nullptr)
            *error = "no bookTicker rows (a trade-only tape cannot drive the mid signal)";
        return true;
    }

    static bool load(const std::string& path, const std::string& symbol_filter, LeadTape& out, std::string* error)
    {
        std::ifstream in(path);
        if (!in)
        {
            if (error != nullptr) *error = "cannot open lead tape: " + path;
            return false;
        }
        return parse(in, symbol_filter, out, error);
    }

    const std::vector<TapeRow>& rows() const { return rows_; }
    bool empty() const { return rows_.empty(); }
    size_t size() const { return rows_.size(); }

   private:
    static void split_csv(const std::string& line, std::vector<std::string>& out)
    {
        out.clear();
        std::string cur;
        for (const char ch : line)
        {
            if (ch == ',')
            {
                out.push_back(cur);
                cur.clear();
            }
            else if (ch != '\r' && ch != '\n')
            {
                cur.push_back(ch);
            }
        }
        out.push_back(cur);
        // A trailing comma ends the loop with an empty `cur`, which the push above already keeps as the final field
        // (`...,` means an empty recv_ms).
    }
    static std::string upper(std::string text)
    {
        for (auto& ch : text)
            if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
        return text;
    }
    static int find_col(const std::vector<std::string>& header, const char* name)
    {
        for (size_t i = 0; i < header.size(); ++i)
        {
            std::string h = header[i];
            while (!h.empty() && (h.back() == '\r' || h.back() == ' ')) h.pop_back();
            if (h == name) return static_cast<int>(i);
        }
        return -1;
    }
    static bool parse_double(std::string_view text, double& out)
    {
        std::string s(text);
        if (s.empty()) return false;
        try
        {
            size_t used = 0;
            out = std::stod(s, &used);
            return used == s.size();
        }
        catch (...)
        {
            return false;
        }
    }
    static bool parse_uint(std::string_view text, uint64_t& out)
    {
        if (text.empty()) return false;
        uint64_t v = 0;
        for (const char ch : text)
        {
            if (ch < '0' || ch > '9') return false;
            v = v * 10 + static_cast<uint64_t>(ch - '0');
        }
        out = v;
        return true;
    }

    std::vector<TapeRow> rows_;
};

// The signal state: fed the tape (causally) and the engine clock, read by the strategy at each view.
class LeadState
{
   public:
    void configure(const Config& cfg) { cfg_ = cfg; }
    const Config& config() const { return cfg_; }
    bool enabled() const { return cfg_.any(); }
    bool freeze_enabled() const { return cfg_.any() && cfg_.freeze_enabled(); }
    bool fair_enabled() const { return cfg_.any() && cfg_.fair_enabled(); }

    // Non-owning: the caller keeps the tape alive for the state's lifetime.
    void attach(const LeadTape* tape)
    {
        tape_ = tape;
        cursor_ = 0;
        hist_.clear();
        has_ext_ = false;
        p_ext_ = 0.0;
        ext_arrival_ = 0;
        frozen_until_[0] = frozen_until_[1] = 0;
        triggers_[0] = triggers_[1] = 0;
        freezes_[0] = freezes_[1] = 0;
        triggers_total_ = 0;
        last_move_bps_ = 0.0;
        last_trigger_ts_ = 0;
    }

    // Process every tape row whose effective time (ts + offset + rtt) is <= now_ms. Idempotent, causal.
    void advance_to(uint64_t now_ms)
    {
        if (!enabled() || tape_ == nullptr) return;
        const int64_t delay = cfg_.delay_ms();
        const auto& rows = tape_->rows();
        while (cursor_ < rows.size())
        {
            const TapeRow& row = rows[cursor_];
            const int64_t eff = static_cast<int64_t>(row.ts) + delay;
            if (eff > static_cast<int64_t>(now_ms)) break;
            process_row(row, eff);
            ++cursor_;
        }
    }

    bool bid_frozen(uint64_t now_ms) const { return freeze_enabled() && now_ms < frozen_until_[0]; }
    bool ask_frozen(uint64_t now_ms) const { return freeze_enabled() && now_ms < frozen_until_[1]; }
    bool freeze_active(uint64_t now_ms) const { return bid_frozen(now_ms) || ask_frozen(now_ms); }

    // P_fair = (1 - w_ext) * P_OKX + w_ext * P_ext_lead. w_ext <= 0, mode off, no external row yet, or a stale
    // external mid return `p_okx` bit-for-bit.
    double blend(double p_okx, uint64_t now_ms) const
    {
        if (!fair_enabled() || cfg_.w_ext <= 0.0 || !has_ext_) return p_okx;
        if (static_cast<int64_t>(now_ms) - ext_arrival_ > static_cast<int64_t>(cfg_.max_age_ms)) return p_okx;
        return (1.0 - cfg_.w_ext) * p_okx + cfg_.w_ext * p_ext_;
    }

    double ext_mid() const { return has_ext_ ? p_ext_ : 0.0; }
    uint64_t ext_ts() const { return ext_ts_; }
    int64_t ext_arrival() const { return ext_arrival_; }
    int64_t ext_age_ms(uint64_t now_ms) const
    {
        return has_ext_ ? static_cast<int64_t>(now_ms) - ext_arrival_ : std::numeric_limits<int64_t>::max();
    }

    uint64_t triggers_bid() const { return triggers_[0]; }
    uint64_t triggers_ask() const { return triggers_[1]; }
    uint64_t triggers_total() const { return triggers_total_; }
    uint64_t freezes_bid() const { return freezes_[0]; }
    uint64_t freezes_ask() const { return freezes_[1]; }
    uint64_t freeze_until_bid() const { return frozen_until_[0]; }
    uint64_t freeze_until_ask() const { return frozen_until_[1]; }
    double last_move_bps() const { return last_move_bps_; }
    uint64_t last_trigger_ts() const { return last_trigger_ts_; }
    size_t rows_processed() const { return cursor_; }
    size_t tape_rows() const { return tape_ == nullptr ? 0 : tape_->size(); }

   private:
    void process_row(const TapeRow& row, int64_t eff)
    {
        const double mid = row.mid;
        // 1) the move over the window ending at this row's own (venue) time, from the rows already processed
        double move = 0.0;
        bool have_move = false;
        if (cfg_.freeze_enabled() && row.ts > cfg_.window_ms)
        {
            const uint64_t target = row.ts - cfg_.window_ms;
            for (auto it = hist_.rbegin(); it != hist_.rend(); ++it)
            {
                if (it->ts <= target)
                {
                    if (it->mid > 0.0 && mid > 0.0)
                    {
                        move = std::log(mid / it->mid) * 1e4;
                        have_move = true;
                    }
                    break;
                }
            }
        }
        // 2) new external mid first: the blend sees this row at its effective time
        p_ext_ = mid;
        ext_ts_ = row.ts;
        ext_arrival_ = eff;
        has_ext_ = true;
        hist_.push_back(row);
        const uint64_t keep = std::max<uint64_t>(cfg_.window_ms * 4, 5000);
        while (!hist_.empty() && hist_.front().ts + keep < row.ts) hist_.pop_front();

        // 3) the directional trigger: up -> ask, down -> bid; a trigger extends, never shortens, a freeze
        if (have_move && std::abs(move) >= cfg_.move_bps)
        {
            const int side = move > 0.0 ? 1 : 0;  // 0 = bid, 1 = ask
            ++triggers_[side];
            ++triggers_total_;
            last_move_bps_ = move;
            last_trigger_ts_ = row.ts;
            const uint64_t until = static_cast<uint64_t>(std::max<int64_t>(eff, 0)) + cfg_.cooldown_ms;
            if (until > frozen_until_[side])
            {
                frozen_until_[side] = until;
                ++freezes_[side];
            }
        }
    }

    Config cfg_;
    const LeadTape* tape_{nullptr};
    size_t cursor_{0};
    std::deque<TapeRow> hist_;
    double p_ext_{0.0};
    uint64_t ext_ts_{0};
    int64_t ext_arrival_{0};
    bool has_ext_{false};
    uint64_t frozen_until_[2]{0, 0};
    uint64_t triggers_[2]{0, 0};
    uint64_t freezes_[2]{0, 0};
    uint64_t triggers_total_{0};
    double last_move_bps_{0.0};
    uint64_t last_trigger_ts_{0};
};

}  // namespace toyquant::lead
