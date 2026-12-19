#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/market_event.h"
#include "common/types.h"
#include "exchange/execution_report.h"
#include "exchange/matching_engine.h"
#include "exchange/order.h"

/*
-------------------------------------------
 ShadowState  (V1 observation/shadow layer, log-only)
-------------------------------------------

The state behind the order record's `--log-shadow-state` columns (default off, write-only).  It is the in-engine
form of the validated prototype in `private/docs/research/okx-v1-shadow-2026-12-19.md` and `research/okx_v1/`:

  * per-order QUEUE TRACKER (replaces `src/exchange/queue_model.h` as the trusted queue estimate): initial external
    queue ahead at ACK = displayed depth at our price minus our own resting at the level (when the feed carries our
    orders, i.e. the live venue feed), then public trades consume from the front and displayed decreases not
    explained by trades are allocated pro-rata (the rule the holdout fill model picks; see the report);
  * L1 state: microprice (Stoikov 2018), OFI L1-L5 (Cont-Kukanov-Stoikov 2014), dual-scale sigma (30 s-2 m and
    15 m-1 h EWMA on 1 s mid returns), and FV_{t+DeltaTau} = microprice + beta*OFI*DeltaTau with the DRIFT term at
    the p50 ack RTT (250 ms) and the RISK term c*sigma*sqrt(DeltaTau) at the p90 (498 ms);
  * EV/cancel shadow: EV_keep = P(fill)*(Edge - AS - fee), EV_new = P(fill)*(Edge_new - AS_new - fee); act only if
    EV_keep < 0 or EV_new - EV_keep > eps, eps = queue value forgone + swap cost.  The decision is computed on
    cancel-request rows (old action = cancel) and on a submission that re-places a recently cancelled same-side
    order (old action = replace): what the hurdle would have done vs what the old engine did.

Nothing in the strategy, the matcher or the accounting reads this state.  With the flag off nothing is constructed,
no hook runs, and the order record keeps its 19- or 24-column shape byte for byte.

Clock note (measured 2026-12-19): the live fill report's `ts` (venue trade time) leads the public trade print by a
median of 394 ms (p25 205 / p75 700).  The tracker consumes public trades on the public feed's clock and adds the
fill's own quantity to `sweep_tracked` on the fill row only for the part the public feed has not yet counted at that
millisecond (the same fallback rule the book-side `sweep_book` uses).  The at-fill queue is the queue at the fill
report row, before the public sweep has printed; the report's public-tape-aligned check (60.3% honest FIFO) is the
reconciliation, not a different tracker.
*/
namespace shadow_model
{
inline constexpr double kLatencyDriftS = 0.250;  // p50 submission -> resting-ack RTT, live 12-19
inline constexpr double kLatencyRiskS = 0.498;   // p90 submission -> resting-ack RTT, live 12-19
inline constexpr double kFillHorizonS = 5.0;
inline constexpr double kFeeMakerBps = 2.0;
inline constexpr double kAsAllInTicks = 2.4;  // 31-day decomposition 2.40 ticks; 12-18 implied 2.62
inline constexpr double kAs5A = 17.585;       // AS5(q) = a - b*exp(-q/tau) bps, 33,141 fills
inline constexpr double kAs5B = 7.745;
inline constexpr double kAs5Tau = 13.107;
// P(fill in 5 s | q, lambda, clip) logistic on the 11-day tracker subset (122,322 orders, 3,882 fills); lambda
// is the prior-5 s same-side aggressive volume at OUR PRICE LEVEL (contracts); temporal holdout AUC 0.643,
// Brier skill +0.56%, ECE 0.62% (fill_model/summary.json).
inline constexpr double kPIntercept = -0.1091101793;
inline constexpr double kPLogQ = -0.3006888047;
inline constexpr double kPLogLam = 0.0831794676;
inline constexpr double kPLogClip = -0.3239632714;
// OFI drift beta: the own-OFI predictive coefficient at DeltaTau = 250 ms is -0.00014 bps/contract on 12-19
// (t -5.8 nonoverlap) and +0.00003 on 12-18 (t +0.7): sign unstable and R^2 <= 0.9%.  The engine shadow sets
// beta = 0, so FV is the Stoikov microprice (fv_shadow_bps = micro_dev_bps); the OFI term stays in the prototype
// and the formula, and the cross-asset +0.20 (LOOP-01) is BTC->UP, not available in an UP-only engine.
inline constexpr double kBetaBpsPerContractL5 = 0.0;
inline constexpr double kCRisk = 1.0;
inline constexpr double kRePlaceWindowMs = 60000.0;
inline constexpr double kEwmaShortHalflifeS = 30.0;
inline constexpr double kEwmaLongHalflifeS = 900.0;
inline constexpr int kSigmaShortWarmup = 30;
inline constexpr int kSigmaLongWarmup = 900;
inline constexpr int kRv15WindowS = 900;  // trailing 15-min window of 1 s mid returns for the I3 budget scale
}  // namespace shadow_model

// One row's shadow cells.  `has_*` = false writes an empty cell (cannot answer), never a fabricated zero.
struct ShadowValues
{
    bool has_queue{false};
    double queue_ahead{0.0};
    double queue_share{0.0};
    double level_depth{0.0};
    double sweep{0.0};
    double age_ms{0.0};
    bool has_fv{false};
    double fv_bps{0.0};
    bool has_sigma{false};
    double sigma_short_bps{0.0};
    bool has_delta{false};
    double delta_bps{0.0};
    bool has_ev{false};
    double ev_keep_bps{0.0};
    double ev_new_bps{0.0};
    double eps_bps{0.0};
    std::string decision;  // KEEP / CANCEL / REPLACE, or empty
};

class ShadowState
{
   public:
    enum class Allocation
    {
        ProRata,
        Conservative,
    };
    // `feed_includes_own`: true only on the live venue feed (the public book carries our real orders once they
    // rest); false on a replay of a public archive, where the archive carries no synthetic orders.  `tick_size` is
    // the instrument's tick; `units_per_contract` is contract_size * quantity_scale (1e7 on UP/DNA/NES).  `allocation`
    // is the rule the holdout fill model picks (see the report).
    ShadowState(bool feed_includes_own, double tick_size, double units_per_contract,
                Allocation allocation = Allocation::ProRata);

    // Feed hooks, called by the pipeline only when the flag is on (the pointer is null otherwise).
    void on_l2_depth(const std::string& symbol, const ExternalLevel* bids, std::size_t bid_count,
                     const ExternalLevel* asks, std::size_t ask_count, uint64_t ts_ms);
    void on_bbo(const BboQuote& quote);
    void on_trade(const MarketTrade& trade);

    // Order-lifecycle hooks, called by OrderRecorder before it writes the row.  `now_us` is the writer's local
    // clock (the age clock); the row's market timestamp is read from the event itself.
    ShadowValues on_submission(const exchange::Order& order, uint64_t now_us);
    ShadowValues on_report(const ExecutionReport& report, uint64_t now_us);
    ShadowValues on_cancel_request(uint64_t order_id, uint64_t now_us);
    ShadowValues on_cancel_ack(uint64_t order_id, uint64_t now_us);

    bool has_view(const std::string& symbol) const;

    // Read-only inputs for the default-off I1/I2/I3 quote policy (`--delta0-spread`, `--dyn-budget`): the same L1
    // sigma and L2 view the shadow columns use.  `sigma_short_bps` is in bps/sqrt(s) and 0 before warmup (30 one-second
    // returns); `queue_ahead_contracts` is the displayed external queue at a candidate quote price, in contracts, never
    // negative (0 with no view).  Nothing in the shadow's own columns or decisions changes because these are read.
    bool has_sigma_short(const std::string& symbol) const;
    double sigma_short_bps(const std::string& symbol) const;
    // I3's sigma object: rv15 = sqrt(mean of squared 1 s mid log returns over the trailing 900 s) * 1e4 * sqrt(60),
    // in bps/sqrt(min); 0 until the 900-slot warm-up is complete (15 min).
    double rv15_bps_min(const std::string& symbol) const;
    double mid_price(const std::string& symbol) const;
    double queue_ahead_contracts(const std::string& symbol, Side side, double price) const;

   private:
    struct Book
    {
        std::vector<std::pair<double, uint64_t>> bids;
        std::vector<std::pair<double, uint64_t>> asks;
        bool seen{false};
    };
    struct L1
    {
        bool has_prev{false};
        double bid_px[5]{};
        double bid_sz[5]{};
        double ask_px[5]{};
        double ask_sz[5]{};
        double mid{0.0};
        double micro{0.0};
        bool has_mid{false};
        std::deque<std::pair<uint64_t, double>> ofi_window;
        double ofi_l5_250{0.0};
        uint64_t last_sec{0};
        double boundary_mid{0.0};
        bool has_boundary_mid{false};
        double var_short{0.0};
        double var_long{0.0};
        int n_returns{0};
        // The trailing 15-min rv15 ring: one slot per elapsed second, each holding that second's squared 1 s log
        // return (bps^2); a gap of dt seconds contributes dt slots of r^2/dt.  Sum kept for an O(1) rv15.
        std::deque<double> rv_sq;
        double rv_sumsq{0.0};
    };
    struct OrderState
    {
        std::string symbol;
        exchange::Side side{exchange::Side::Buy};
        double price{0.0};
        double qty{0.0};
        double remaining{0.0};
        double q_ahead{0.0};
        double sweep{0.0};
        double last_ext_disp{0.0};
        double trades_since_book{0.0};
        uint64_t sub_ts_ms{0};
        uint64_t sub_local_us{0};
        uint64_t ack_ts_ms{0};
        bool acked{false};
        bool has_display{false};
        // q at the start of the latest trade millisecond: the public trade that fills us is applied before the
        // fill report reaches the writer, so the at-fill queue is the state before that millisecond's trades.
        double q_before_ms{0.0};
        uint64_t last_trade_ts{0};
    };
    struct LastCancelled
    {
        bool valid{false};
        std::string symbol;
        exchange::Side side{exchange::Side::Buy};
        double q_ahead{0.0};
        double edge_bps{0.0};
        double ev_keep_bps{0.0};
        double eps_bps{0.0};
        uint64_t ts_ms{0};
    };
    struct LevelKey
    {
        std::string symbol;
        Side side{Side::Buy};
        int64_t price{0};
        bool operator==(const LevelKey& other) const
        {
            return side == other.side && price == other.price && symbol == other.symbol;
        }
    };
    struct LevelKeyHash
    {
        std::size_t operator()(const LevelKey& key) const;
    };

    static int64_t price_key(double price);
    static Side feed_side(exchange::Side side) { return side == exchange::Side::Buy ? Side::Buy : Side::Sell; }
    static const char* side_token(exchange::Side side) { return side == exchange::Side::Buy ? "B" : "S"; }
    std::string cancel_key(const std::string& symbol, exchange::Side side) const;
    double displayed(const Book& book, exchange::Side side, double price) const;
    double own_at_level(const std::string& symbol, exchange::Side side, double price) const;
    void add_own(const std::string& symbol, exchange::Side side, double price, double delta);
    double level_flow_5s(const std::string& symbol, exchange::Side side, double price, uint64_t ts_ms) const;
    double tick_bps_for(const std::string& symbol, double mid) const;
    double p_fill(double q, double lambda, double clip, double h_s) const;
    double as5(double q) const;
    double as_allin(double q, double tick_bps) const;
    double contracts_of(double engine_units) const { return engine_units / units_per_contract_; }
    double edge_bps_for(const std::string& symbol, exchange::Side side, double price) const;
    ShadowValues base_values(const OrderState& order, uint64_t now_us, double level_depth, double own_level) const;
    ShadowValues ev_values(const OrderState& order, uint64_t now_us) const;

    bool feed_includes_own_;
    double tick_size_;
    double units_per_contract_;
    Allocation allocation_;
    std::unordered_map<std::string, Book> books_;
    std::unordered_map<std::string, L1> l1_;
    std::unordered_map<uint64_t, OrderState> orders_;
    std::unordered_map<LevelKey, double, LevelKeyHash> own_level_;
    std::unordered_map<LevelKey, std::pair<uint64_t, double>, LevelKeyHash> level_trade_ms_;  // last trade ms, vol
    std::unordered_map<LevelKey, std::deque<std::pair<uint64_t, double>>, LevelKeyHash> level_trades_;
    std::unordered_map<std::string, LastCancelled> last_cancelled_;
    uint64_t last_market_ts_{0};
};
