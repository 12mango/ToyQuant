#include "app/app_config.h"

// The generated parse table, range checks and live `--help` paragraphs: `config/params_schema.yaml` is the
// declaration, this header the copy. Written by tools/gate/params_schema_gen.py --cpp at build time.
#include "app_config_gen.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>
#include <system_error>

#include "common/instrument_spec.h"
#include "exchange/iteration_policy.h"
#include "utils/stage_profiler.h"

#ifndef PROJECT_ROOT_DIR
#define PROJECT_ROOT_DIR "."
#endif

namespace
{
// The accepted strategy names, in one place. The usage text prints this list and the validation below
// searches it, so a name cannot be accepted without being documented: the two were written out
// separately, and four names (`l2_baseline`, `l2_depth`, `l2_micro`, `l2_flow`) were accepted while the
// usage text stopped short of them. The order is the order the usage text prints, grouped by family.
constexpr std::array<std::string_view, 20> kStrategyNames = {
    // The touch-only baselines. Neither implements the L2 entry point, so neither sees depth.
    "optimized", "naive",
    // The frozen L1 line, kept so recorded results stay reproducible rather than re-measured.
    "l1", "passive_l1", "inventory_aware_l1", "flow_aware_l1", "active_l1",
    // The active L2 line. These are one class under several signal configs, which is why the names
    // outnumber the classes they select.
    "l2", "passive_l2", "l2_baseline", "l2_depth", "l2_micro", "l2_flow", "flow_aware_l2", "l2_onesided",
    "inventory_aware_l2", "active_l2", "adaptive_l2",
    // The non-market-making line: a signal sets a target position instead of a quote.
    "trend_l2",
    // The execution line: a parent order from the configuration and a schedule, with no direction of its own.
    "execution_l2",
};
constexpr std::string_view kDefaultStrategyName = "optimized";

// The live keys' flag strings and parsing are generated from config/params_schema.yaml (app_config_gen.h), so only
// the non-live flags' constants live here.
// The effective venue tick override (replay-only): a venue that has moved its tickSz (OKX UP/NES 0.0001 -> 0.00001
// on 2026-12-25) must be replayable without editing the compiled InstrumentSpec. --venue-tick-size=T names the
// effective tick; a value differing from the compiled spec is refused unless --venue-tick-ack acknowledges it, and
// the acknowledged run logs a [TICK] warning. A run naming neither keeps the compiled tick and every recorded number.
constexpr std::string_view kVenueTickSizePrefix = "--venue-tick-size=";
constexpr std::string_view kVenueTickAckFlag = "--venue-tick-ack";
constexpr std::string_view kProfileStagesPrefix = "--profile-stages=";
constexpr std::string_view kLivePacingPrefix = "--live-pacing=";
constexpr std::string_view kRecordPrefix = "--record=";
constexpr std::string_view kFeedThreadFlag = "--feed-thread";
constexpr std::string_view kRingCapacityPrefix = "--ring-capacity=";
constexpr std::string_view kWebSocketTargetPrefix = "--ws-target=";
constexpr std::string_view kWebSocketRingPrefix = "--ws-ring-capacity=";
constexpr std::string_view kIdleWaitPrefix = "--idle-wait-us=";
constexpr std::string_view kPaperBrokerFlag = "--paper-broker";
constexpr std::string_view kBrokerRejectPrefix = "--broker-reject-every=";
constexpr std::string_view kBrokerPartialPrefix = "--broker-partial-every=";
constexpr std::string_view kBrokerDropPrefix = "--broker-drop-every=";
constexpr std::string_view kBrokerOutageAfterPrefix = "--broker-outage-after=";
constexpr std::string_view kBrokerOutageHoldsPrefix = "--broker-outage-holds=";
constexpr std::string_view kOrderGatewayFlag = "--order-gateway";
constexpr std::string_view kGatewayAckTimeoutPrefix = "--gateway-ack-timeout-us=";
constexpr std::string_view kGatewayRetryTimeoutFlag = "--gateway-retry-timeouts";
constexpr std::string_view kMaxPositionPrefix = "--max-position=";
constexpr std::string_view kParticipationLimitPrefix = "--participation-limit=";
constexpr std::string_view kTimeInForcePrefix = "--time-in-force=";
constexpr std::string_view kSettleTakerPrefix = "--settle-taker-bps=";
constexpr std::string_view kTrendParamsPrefix = "--trend-params=";
constexpr std::string_view kTrendEntryPrefix = "--trend-entry=";
// The size throttle's two knobs: the adverse mark that arms it, and the size the adding side is cut to while armed.
constexpr std::string_view kThrottleAdversePrefix = "--throttle-adverse-bps=";
constexpr std::string_view kThrottleUnitsPrefix = "--throttle-units=";
// The replay-only bps floors under the tick rulers (task-40; not live keys, not in config/params_schema.yaml).
constexpr std::string_view kPauseFloorBpsPrefix = "--pause-floor-bps=";
constexpr std::string_view kRefreshFloorBpsPrefix = "--refresh-floor-bps=";
constexpr std::string_view kAmendInsteadOfCancelFlag = "--amend-instead-of-cancel";
constexpr std::string_view kDepthLevelsPrefix = "--depth-levels=";
constexpr std::string_view kInventoryTierFracPrefix = "--inventory-tier-frac=";
constexpr std::string_view kInventoryTierBpsPrefix = "--inventory-tier-bps=";
// The wall-persistence gate: how long a book level must stand before its quantity counts as credible depth, and
// whether a young level is zeroed (binary) or weighted by its age (smooth).
constexpr std::string_view kWallGateMsPrefix = "--wall-gate-ms=";
constexpr std::string_view kWallGateBinaryPrefix = "--wall-gate-binary=";
constexpr std::string_view kWallGateNormPrefix = "--wall-gate-norm=";
// The single-sided flow bias: the trade-imbalance thresholds of the hysteresis band (the side the flow hits is pulled).
constexpr std::string_view kSingleSidedEnterPrefix = "--single-sided-enter=";
constexpr std::string_view kSingleSidedExitPrefix = "--single-sided-exit=";
// The Hawkes flow-nowcast arm: the intensity decay (ms) and the share above which the side the flow hits is pulled.
constexpr std::string_view kHawkesTauPrefix = "--hawkes-tau-ms=";
constexpr std::string_view kHawkesRatioPrefix = "--hawkes-ratio=";
// The conditional arm's 1 s move threshold (bps).
constexpr std::string_view kHawkesMovePrefix = "--hawkes-move-bps=";
// The inventory-scaled clip (the large-tick volume skew): <percent>:<scale> bands on the adding side's new quotes.
constexpr std::string_view kVolumeSkewPrefix = "--volume-skew=";
// The ML toxicity gate (the M2 line, replay-only): the frozen cal quantile cell, the retreat's ticks and its TTL.
constexpr std::string_view kMlToxicityQuantilePrefix = "--ml-toxicity-quantile=";
constexpr std::string_view kMlToxicityTicksPrefix = "--ml-toxicity-ticks=";
constexpr std::string_view kMlToxicityTtlPrefix = "--ml-toxicity-ttl-ms=";
constexpr std::string_view kMlToxicityInventoryPrefix = "--ml-toxicity-inventory-frac=";
constexpr std::string_view kMlToxicityModelPrefix = "--ml-toxicity-model=";
constexpr std::string_view kMlToxicityBandPrefix = "--ml-toxicity-band=";
constexpr std::string_view kMlToxicityExtremeTakerPrefix = "--ml-toxicity-extreme-taker=";
constexpr std::string_view kMlFeatureDumpPrefix = "--dump-ml-features=";
constexpr std::string_view kMlFeatureDumpEveryPrefix = "--dump-ml-every=";
constexpr std::string_view kMlFlatModelPrefix = "--ml-toxicity-flat-model=";
constexpr std::string_view kHawkesHoldPrefix = "--hawkes-hold-ms=";
// The displayed-imbalance hysteresis: the touch imbalance magnitude and the thin side's widening in ticks.
constexpr std::string_view kObiAdverseThresholdPrefix = "--obi-adverse-threshold=";
constexpr std::string_view kObiAdverseTicksPrefix = "--obi-adverse-ticks=";
// The B5 top-1 imbalance guard (replay-only): the at-risk side is cancelled and withheld at or above this magnitude.
constexpr std::string_view kObiCancelThresholdPrefix = "--obi-cancel-threshold=";
// V2 Module 2 generic depth-adaptive sizing (replay-only, out/v2daswork).
constexpr std::string_view kV2DasLevelsPrefix = "--v2-das-levels=";
constexpr std::string_view kV2DasTargetFracPrefix = "--v2-das-target-frac=";
constexpr std::string_view kV2DasTargetFloorPrefix = "--v2-das-target-floor-usd=";
constexpr std::string_view kV2DasTargetCapPrefix = "--v2-das-target-cap-usd=";
constexpr std::string_view kV2DasLmaxFracPrefix = "--v2-das-lmax-frac=";
constexpr std::string_view kV2DasLmaxFloorPrefix = "--v2-das-lmax-floor-usd=";
constexpr std::string_view kV2DasLmaxCapPrefix = "--v2-das-lmax-cap-usd=";
constexpr std::string_view kV2DasTurnoverWindowPrefix = "--v2-das-turnover-window-s=";
constexpr std::string_view kV2DasTurnoverRefPrefix = "--v2-das-turnover-ref=";
constexpr std::string_view kV2DasTurnoverExpPrefix = "--v2-das-turnover-exp=";
constexpr std::string_view kV2DasTurnoverFloorPrefix = "--v2-das-turnover-floor=";
constexpr std::string_view kV2DasTurnoverCapPrefix = "--v2-das-turnover-cap=";
// H2 risk/exposure normalizer flags.
constexpr std::string_view kV2DasH2Prefix = "--v2-das-h2=";
constexpr std::string_view kV2DasH2bPrefix = "--v2-das-h2b=";
constexpr std::string_view kV2DasH2bFloorPrefix = "--v2-das-h2b-floor-frac=";
constexpr std::string_view kV2DasH2bDropCapPrefix = "--v2-das-h2b-drop-cap-frac=";
constexpr std::string_view kV2DasDepthWindowPrefix = "--v2-das-depth-window-s=";
constexpr std::string_view kV2DasDepthMinSamplesPrefix = "--v2-das-depth-min-samples=";
constexpr std::string_view kV2DasLmaxRateUpPrefix = "--v2-das-lmax-rate-up-per-s=";
constexpr std::string_view kV2DasLmaxRateDownPrefix = "--v2-das-lmax-rate-down-per-s=";
constexpr std::string_view kV2DasExposureHeadroomPrefix = "--v2-das-exposure-headroom-frac=";
constexpr std::string_view kFlowGuardPrefix = "--flow-guard=";
constexpr std::string_view kTradeWindowPrefix = "--trade-window=";
constexpr std::string_view kToxicityFlowThresholdPrefix = "--toxicity-flow-threshold=";
constexpr std::string_view kToxicityImbalancePrefix = "--toxicity-imbalance=";
// The time-decaying skew and the clock it counts down from: Avellaneda-Stoikov's `T - t` needs a session start, and the
// wind-down's end is the same minute-of-day the rest of the tail logic reads.
constexpr std::string_view kAsSkewPrefix = "--as-skew-bps=";
constexpr std::string_view kSchedulePrefix = "--schedule=";
constexpr std::string_view kRuntimeJsonPrefix = "--runtime-json=";
constexpr std::string_view kSessionStartPrefix = "--session-start=";
// The two generated flags that are tracked for explicit presence (D4/D5): their AppConfig defaults are the engine's
// own (9.0 ticks/s, 4 rungs), so validation must know whether a run actually named the flag before refusing it as an
// incomplete configuration.
constexpr std::string_view kPauseTicksPrefix = "--pause-ticks-per-second=";
constexpr std::string_view kDepthLadderMaxPrefix = "--depth-ladder-max=";
constexpr std::string_view kTrendSignalPrefix = "--trend-signal=";
constexpr std::string_view kTrendBurstPrefix = "--trend-burst=";
// The reduction slice's boundary, as a fraction of the inventory cap.
constexpr std::string_view kInvAboveFracPrefix = "--inv-above-frac=";
constexpr std::string_view kCloseSidePrefix = "--close-side-ticks=";
// The exit-side quote floor: the reducing side may not quote closer than this to the fair (the P1 mechanism).
constexpr std::string_view kCloseFloorTicksPrefix = "--close-floor-ticks=";
constexpr std::string_view kCloseFloorFracPrefix = "--close-floor-frac=";
// The high-price short-inventory cap: the B1 engine arm (a binary reference price and a fraction of the cap), and its
// B2 dwell gate.
constexpr std::string_view kHighPriceShortCapPrefix = "--high-price-short-cap=";
constexpr std::string_view kHighPriceShortCapDwellMsPrefix = "--high-price-short-cap-dwell-ms=";
// Line-C I3 condition arms (replay-only, owner round 10): the inventory activation gate and the keep-skew arm.
constexpr std::string_view kDynBudgetActivatePrefix = "--dyn-budget-activate=";
constexpr std::string_view kDynBudgetActivateInvFracPrefix = "--dyn-budget-activate-inv-frac=";
// Owner P1 skew curve (replay-only): the inventory skew's shape; linear is the recorded arithmetic.
constexpr std::string_view kSkewCurvePrefix = "--skew-curve=";
// Full-stack archetype glue (live key since the 2026-12-21 C1_as10 directive): zero only the proportional
// inventory shift, keeping the A-S term. `--linear-skew-off=1`/`=0` stays hand-parsed for arms files; the bare
// switch is the generated live flag.
constexpr std::string_view kLinearSkewOffPrefix = "--linear-skew-off";
constexpr std::string_view kSkewPowerPrefix = "--skew-power=";
constexpr std::string_view kSkewKneeFracPrefix = "--skew-knee-frac=";
// The deep-band instruments: the exit-size reduction and the entry-side widening.
constexpr std::string_view kExitSizeFracPrefix = "--exit-size-frac=";
constexpr std::string_view kExitStateTicksPrefix = "--exit-state-ticks=";
constexpr std::string_view kExitStateFracPrefix = "--exit-state-frac=";
constexpr std::string_view kEntryWidenTicksPrefix = "--entry-widen-ticks=";
constexpr std::string_view kEntryWidenFracPrefix = "--entry-widen-frac=";
// The inventory-conditional layer gate and the aging phases (replay-only, default off).  The add-stop clock
// (--aging-add-stop-s), the A1 soft-age mode (--aging-add-stop-mode) and the clip taper (--clip-taper-p) are live keys
// since ops/up-live-usd-cap and are parsed by the generated table; --aging-walk-s/--aging-taker-s stay replay-only.
constexpr std::string_view kLayerGatePosFracPrefix = "--layer-gate-pos-frac=";
constexpr std::string_view kAgingWalkPrefix = "--aging-walk-s=";
constexpr std::string_view kAgingTakerPrefix = "--aging-taker-s=";
constexpr std::string_view kAgingTakerSlicePrefix = "--aging-taker-slice-ct=";
// NES native Phase 0: aging clocks and the ∫u dt position-time budget. Promoted to live keys (research/up-live-keys);
// the diffusion threshold, min-adverse conjunction and min-s floor stay replay-only.
constexpr std::string_view kAgingAddStopMinAdversePrefix = "--aging-add-stop-min-adverse-bps=";
constexpr std::string_view kAgingAddStopDiffusionKPrefix = "--aging-add-stop-diffusion-k=";
constexpr std::string_view kAgingAddStopMinSPrefix = "--aging-add-stop-min-s=";
constexpr std::string_view kTakerFeeBpsPrefix = "--taker-fee-bps=";
// M2a clip taper is a live key; M3 state-conditional active exit and M4 layer allocation remain replay-only.
constexpr std::string_view kStateTakerUSafePrefix = "--state-taker-u-safe=";
constexpr std::string_view kStateTakerTPrefix = "--state-taker-t=";
constexpr std::string_view kStateTakerSliceFracPrefix = "--state-taker-slice-frac=";
constexpr std::string_view kStateTakerWalkTicksPrefix = "--state-taker-walk-ticks=";
constexpr std::string_view kStateTakerPassiveTicksPrefix = "--state-taker-passive-ticks=";
constexpr std::string_view kStateTakerRvMultPrefix = "--state-taker-rv-mult=";
constexpr std::string_view kStateTakerMoveTicksPrefix = "--state-taker-move-ticks=";
constexpr std::string_view kStateTakerMoveWindowPrefix = "--state-taker-move-window-s=";
constexpr std::string_view kLayerFracPrefix = "--layer-frac=";
// Chain 1 USD-ized position cap (live key since ops/up-live-usd-cap, default off): L_max,USD = K * --target-notional-usd,
// the contract cap recomputed per view at the reference mid.  Since research/up-live-keys the linked s/e multipliers
// are live keys too (--usd-cap-stop-mult / --usd-cap-exposure-mult; defaults 1.860465/7.720930).
// P1-1a closing-side give and P1-1b cancel in-flight adds (replay-only, default off): the two |position| hysteresis
// pairs in contracts and the closing-side distance in ticks.
constexpr std::string_view kCloseGiveCtOnPrefix = "--close-give-ct-on=";
constexpr std::string_view kCloseGiveCtOffPrefix = "--close-give-ct-off=";
constexpr std::string_view kCloseGiveTicksPrefix = "--close-give-ticks=";
constexpr std::string_view kCancelAddsCtOnPrefix = "--cancel-adds-ct-on=";
constexpr std::string_view kCancelAddsCtOffPrefix = "--cancel-adds-ct-off=";
constexpr std::string_view kQueueChunksPrefix = "--queue-chunks=";
constexpr std::string_view kQueueSeedPrefix = "--queue-seed=";
constexpr std::string_view kArrivalSharePrefix = "--arrival-share=";
constexpr std::string_view kTraceOrderPrefix = "--trace-order=";
constexpr std::string_view kFundingRatesPrefix = "--funding-rates=";
constexpr std::string_view kSymbolAPrefix = "--symbol-a=";
constexpr std::string_view kCalibPrefix = "--calib=";
constexpr std::string_view kCalibConfigPrefix = "--calib-config=";
constexpr std::string_view kCalibHashPrefix = "--calib-hash=";
constexpr std::string_view kSymbolBPrefix = "--symbol-b=";
// The second book of an l2_replay run. `--symbol-b` is shared with the carry mode, which is why it is declared
// above with the carry flags rather than here: one name, one symbol, one meaning.
constexpr std::string_view kTradesBPrefix = "--trades-b=";
constexpr std::string_view kDepthBPrefix = "--depth-b=";
// Where a run reads a session to resume from: the other half of `--snapshot-out`.
constexpr std::string_view kSnapshotInPrefix = "--snapshot-in=";
constexpr std::string_view kReplayOrdersPrefix = "--replay-orders=";
constexpr std::string_view kNotionalPrefix = "--notional-usd=";
constexpr std::string_view kLongPrefix = "--long=";
constexpr std::string_view kMakerFeePrefix = "--maker-fee-rate=";
constexpr std::string_view kFeeSchedulePrefix = "--fee-schedule=";
// The logged quote reference (`--log-fair-ref`, log-only) and the segmented-session carry (`--continuous-replay`,
// research-only); both are switches that accept a bare name or `=1` / `=0` for arms files.
constexpr std::string_view kLogFairRefFlag = "--log-fair-ref";
constexpr std::string_view kContinuousReplayFlag = "--continuous-replay";
constexpr std::string_view kMetricsFlag = "--metrics";
constexpr std::string_view kMarkoutHorizonPrefix = "--markout-horizon=";
constexpr std::string_view kParentPrefix = "--parent=";
constexpr std::string_view kAlgoPrefix = "--algo=";
constexpr std::string_view kAlgoEntryPrefix = "--algo-entry=";
constexpr std::string_view kFlattenBandPrefix = "--flatten-band=";
}  // namespace

std::string to_abs_path(const std::string& input_path)
{
    namespace fs = std::filesystem;
    fs::path p(input_path);
    if (p.is_absolute()) return p.string();
    // A relative path is the operator's, resolved against where the process runs -- never against a path baked in at build
    // time. `PROJECT_ROOT_DIR` is a compile-time macro, so a binary built on a CI runner carried that runner's own checkout
    // directory inside it and died on the host with `failed to create log directory ...: Permission denied` (measured
    // 2026-11-27, the sixth deploy). The unit sets `WorkingDirectory=/opt/toyquant`, so `logs` and `data/runtime` resolve
    // there and are writable by the service user; `TOYQUANT_ROOT` overrides it for a run started from somewhere else.
    if (const char* root = std::getenv("TOYQUANT_ROOT"); root != nullptr && *root != '\0')
        return (fs::path(root) / p).string();
    std::error_code error;
    const fs::path here = fs::current_path(error);
    if (error) return p.string();
    return (here / p).string();
}

bool parse_integer(const std::string& value, int& result)
{
    if (value.empty()) return false;

    const char* begin = value.data();
    const char* end = begin + value.size();
    const auto parsed = std::from_chars(begin, end, result);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

bool parse_unsigned(const std::string& value, uint64_t& result)
{
    if (value.empty()) return false;

    const char* begin = value.data();
    const char* end = begin + value.size();
    const auto parsed = std::from_chars(begin, end, result);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

// A finite double that consumes the whole spelling: `--usd-cap-k=4abc` is refused rather than read as 4.
bool parse_double(const std::string& value, double& result)
{
    if (value.empty()) return false;
    std::istringstream stream(value);
    double parsed = 0.0;
    if (!(stream >> parsed)) return false;
    stream >> std::ws;
    if (!stream.eof() || !std::isfinite(parsed)) return false;
    result = parsed;
    return true;
}

// A bare switch that also accepts =1 / =0 for arms files; any other suffix is refused by name rather than read as
// truthy (the same shape `--linear-skew-off` hand-parses).
bool parse_switch(const std::string& flag, std::string_view name, bool& out, std::string& error)
{
    if (flag == name)
    {
        out = true;
        return true;
    }
    if (flag.size() > name.size() && flag[name.size()] == '=')
    {
        const std::string value = flag.substr(name.size() + 1);
        if (value == "1")
        {
            out = true;
            return true;
        }
        if (value == "0")
        {
            out = false;
            return true;
        }
    }
    error = std::string(name) + " is a switch: name it bare, or " + std::string(name) + "=1 / =0";
    return false;
}

bool parse_time_in_force(const std::string& value, TimeInForce& result)
{
    if (value == "gtc") result = TimeInForce::Gtc;
    else if (value == "ioc") result = TimeInForce::Ioc;
    else if (value == "fok") result = TimeInForce::Fok;
    else return false;
    return true;
}

bool parse_queue_model(const std::string& value, QueueModel& result)
{
    if (value == "conservative") result = QueueModel::Conservative;
    else if (value == "prorata") result = QueueModel::ProRata;
    else if (value == "lumpy") result = QueueModel::Lumpy;
    else if (value == "optimistic") result = QueueModel::Optimistic;
    else return false;
    return true;
}

void print_usage(const char* executable)
{
    std::cerr << "Usage: " << executable << " csv [path_to_csv] [ms_delay] [strategy]\n";
    std::cerr << "   or: " << executable << " udp <port> [strategy]\n";
        std::cerr << "   or: " << executable
              << " replay <agg_trades_csv> <bbo_csv> <symbol> [ms_delay] [strategy] "
                  "[quantity_scale] [queue_model] [--no-output] [--fast-validation]\n";
        std::cerr << "   or: " << executable
                      << " l2_replay <trades_csv[.gz]> <depth_or_incremental_csv> <symbol> "
                         "[ms_delay] [strategy] [quantity_scale] [queue_model] [--no-output] "
                         "[--fast-validation] [--profile-stages[=interval]] [--live-pacing[=speed]]\n";
        std::cerr << "   or: " << executable
                      << " ws <host:port> <symbol> [strategy] [quantity_scale] [queue_model] "
                         "[--ws-target=/path] [--ws-seconds=N] [--ws-ring-capacity=N] "
                         "[--idle-wait-us=N] [--no-output] [--fast-validation] "
                         "[--record=PREFIX] [--feed-thread] [--paper-broker]; the live twin of "
                         "l2_replay, reading the same replay shapes over a websocket instead of from "
                         "files\n";
        std::cerr << "   or: " << executable
                      << " carry <leg_a_funding_csv> <leg_b_funding_csv> --symbol-a=SYM --symbol-b=SYM "
                         "[--notional-usd=N] [--long=b]\n";
        std::cerr << "   second book: --symbol-b=SYM --trades-b=FILE --depth-b=FILE (l2_replay only) "
                     "replays two instruments into one account -- a book, a decision layer and a venue per "
                     "symbol, interleaved by timestamp -- and the [EXPOSURE] line then reports the two legs' "
                     "gross exposure against their net\n";
        std::cerr << "   session: --snapshot-out=FILE writes the session -- account, positions, marks, working "
                     "orders, clock, next order id -- when the run ends, and --snapshot-in=FILE takes one over: the "
                     "account is restored, every order the snapshot listed is asked about at the venue (a live "
                     "one is cancelled, a forgotten one is counted), and the run replays its file from the first "
                     "line while holding its own orders until the snapshot's clock\n";
        std::cerr << "   continuous: --continuous-replay (l2_replay, research-only, default off) treats a schedule's "
                     "internal standby gap as a pause: the first active window starts cold, every later boundary "
                     "carries the position, average entry, aging clock, budget and view state, and only the feed-end "
                     "close-out flattens; off, every boundary resets and closes out as before\n";
        app_config_gen::print_live_help("end of session", std::cerr);
        app_config_gen::print_live_help("order leg", std::cerr);
        std::cerr << "   order replay: --replay-orders=PREFIX makes <prefix>_orders.csv the run's venue and releases "
                     "each recorded report on the clock it was recorded with, so a session is replayed rather than "
                     "believed; it is l2_replay and ws only, and refused with --live-orders and --record-orders\n";
        app_config_gen::print_live_help("live order leg", std::cerr);
        std::cerr << "   optional flags: --no-output | --fast-validation (l2_replay only) | "
                     "--profile-stages[=N] prints sampled per-stage timings (l2_replay only, default interval 64) | "
                     "--order-size=N, --inventory-limit=N, --skew-limit=N and --max-position=N override the "
                     "values derived from the instrument quantity scale (--skew-limit is the position the quote "
                     "skew is normalized against; default: --inventory-limit) | --base-spread-ticks=N "
                     "sets the quote half-spread, 1 being the venue touch\n";
        std::cerr << "   overrides: --inventory-shift-ticks=N shifts the inventory-aware quotes by N ticks "
                     "--calib=auto|off|require (default auto) | --calib-config=PATH | --calib-hash=SHA256 | "
                     "at a full position, --refresh-price-ticks=N is how far the strategy's own fair price "
                     "has to move before its resting quotes are pulled and replaced (or --refresh-price-bps=D for "
                     "the same threshold in basis points of the last quoted fair; name one ruler; --refresh-floor-bps=F "
                     "replay-only is a bps floor under the tick ruler: max(refresh ticks * tick, F bps of the last fair)), "
                     "--edge-cover-ticks=N "
                     "requires a quote to cover N ticks on top of the maker fee before it is placed, and "
                     "--min-spread-ticks=N quotes only where the touch is at least N ticks wide, and "
                     "--max-spread-ticks=N quotes only where it is narrower than N; 0 leaves each of them at "
                     "the strategy's own setting. --jump-window-ms=N, --jump-ticks=T (or --jump-bps=B, the same "
                     "trigger in basis points, or --jump-bps-per-tick=K, the threshold max(20, K * tick_bps) bps with "
                     "tick_bps = tick_size / mid * 1e4; name one ruler) and --jump-cooldown-ms=C pull the quotes when "
                     "the mid moves past the ruler inside N milliseconds and hold them off for C, while "
                     "--jump-directional pulls only "
                     "the side the sweep hit (a downward jump freezes the bid, an upward one the ask) so the other side "
                     "keeps quoting, while --jump-safe-reprice re-prices that safe side to the current fair on the view "
                     "that arms the freeze, and --kill-switch-reduce-only turns the loss latch into a reduce-only halt "
                     "(the opening side silent, a clamped closing side kept; --reduce-only-offset-ticks=N leans it in and "
                     "--reduce-only-taker-after-s=X crosses the spread after X seconds without a reduction); "
                     "and --advance-debounce-ms=D holds back only the side that would "
                     "move towards the market, for D milliseconds after the fair price last moved. "
                     "--close-side-ticks=N brings the side that reduces the position in to N ticks while the "
                     "position is not flat, leaving the adding side at its own distance; --close-floor-ticks=N holds "
                     "the reducing side at least N ticks from the fair while not flat (--close-floor-frac=F keeps the "
                     "floor only once |position|/inventory_limit reaches F); --exit-size-frac=F quotes the reducing "
                     "side at F of its size while |position|/inventory_limit >= --exit-state-frac and the episode's "
                     "adverse displacement is under --exit-state-ticks and neither #4 retreat is on; --entry-widen-ticks=N "
                     "moves the adding side N ticks further from the fair while |position|/inventory_limit >= "
                     "--entry-widen-frac; and --extra-layers=L quotes "
                     "--state-routed-exit routes the quiet-state hold and the drift-state stop-adding/deep bleed "
                     "from the engine's jump gate (--state-routed-no-taker drops the bleed leg); "
                     "L further passive layers one tick behind the first; --quote-distance-bps=D sets the half width "
                     "in basis points of the reference price -- max(min_ticks, round(D / tick_bps)) ticks of the "
                     "effective tick, the same economic distance on every instrument and tick regime, with min_ticks "
                     "2 by default (the recorded rule) and 1 when --venue-tick-size is named; the replay-only "
                     "effective venue tick --venue-tick-size=T sets the tick the book, matcher, validators and bps "
                     "conversion use (a venue tickSz change without a compiled-spec edit), and a T differing from "
                     "the compiled spec is refused unless --venue-tick-ack acknowledges it (the run then logs a "
                     "[TICK] warning and uses T); the Phase-0 iteration policy (default off, no profile "
                     "carries it): --target-notional-usd=USD sizes a quote as round(USD/(P x ctVal)) contracts "
                     "clipped to lot/min; the Chain 1 USD-ized cap (live key, default off): --usd-cap-k=K>0 sets "
                     "L_max,USD = K*N0 with N0 = --target-notional-usd>0, recomputes the contract cap per view at the "
                     "reference mid P = (bid+ask)/2 as L0_ct(P) = max(1, floor(K*N0/(P*ctVal))) (ctVal = 10 on UP, "
                     "P the view mid the I1 clip reads; no look-ahead), feeds it to every risk_limit() consumer (hard "
                     "cap, clip taper u, room lock, onesided/layer/entry-widen/state-taker gates, and the A-S comfort "
                     "unless --skew-limit names a separate comfort), and turns the I1 room lock on so |position| + "
                     "same-side working + new clip <= L0_ct(P); it also derives kill_switch_loss_usd = s*K*N0 and "
                     "max_exposure_usd = e*K*N0 with --usd-cap-stop-mult/--usd-cap-exposure-mult (live keys since "
                     "research/up-live-keys; defaults 32/17.20 = 1.860465 and 132.8/17.20 = 7.720930, reproducing "
                     "$32/$132.80 at K=4; a profile names its own s/e, e.g. 0.5/1.5 for $25.80/$77.40 at K=12, N0=4.30), "
                     "accepted on l2_replay/ws/live, needs --target-notional-usd>0, refuses --inventory-limit, and "
                     "accepts an explicit --kill-switch-loss-usd/--max-exposure-usd only when equal to s*K*N0/e*K*N0 "
                     "within 0.01 (else refused naming both values; absent -> derived; the schedule-row cap is ignored "
                     "while --usd-cap-k is on), and appends l_max_usd and L0_ct to the [I1] line; absent/off is "
                     "bit-identical to the contract cap; the P1 merged rule "
                     "(owner 2026-12-20; default off) adds two constraints on "
                     "that path, no second size mode: --own-share-cap=S_MAX (a fraction in (0,1]) caps the clip at "
                     "S_MAX * q_med, q_med the per-side rolling median of the displayed queue ahead at the candidate "
                     "quote price over the trailing --q-med-window-sec=W seconds (default 60; warm once >=3 samples "
                     "and W/2 seconds, else the instantaneous q is used; q_med=0 leaves the share cap inactive; "
                     "floor_lot(S_MAX*q_med) below the venue minimum suppresses that side), and the room lock caps "
                     "the adding side at L0 - |position| (L0 = the inventory cap; reducing/exit never blocked; room "
                     "below the venue minimum suppresses that side); --q-med-window-sec needs --own-share-cap and "
                     "the cap needs --target-notional-usd>0; the hard cap and I3 still apply, and --delta0-spread sets the half-width to max(1, round(delta0/tick_bps)) "
                     "ticks with delta0 = 2 bps + max(17.583, AS5(q), 2.4*tick_bps) + c*sigma_short*sqrt(0.498) bps; "
                     "--l5-guard makes a quote reduce-only silent while the L5 per-fill EV = capture_ticks*tick_bps "
                     "- 2 - max(17.583, AS5(q), 2.4*tick_bps) is at or below --l5-margin-bps (default 0; "
                     "--l5-capture-ticks default 3.0); --dyn-budget scales the cap L_eff = min(L0, round(L0*s)) and the "
                     "skew comfort C_eff = min(C0, round(C0*s)) by s = clip(sigma_ref/rv15, --dyn-budget-lo, "
                     "--dyn-budget-hi), rv15 the trailing 15-min 1 s-return sigma in bps/sqrt(min), sigma_ref "
                     "--dyn-budget-vol-ref-bps (default 25.94); every one of them is off by default and none changes a "
                     "recorded run, and the I1/I2/I3 decisions are logged as [I1]/[I2]/[I3] lines; the Line-C "
                     "condition arms are replay-only and default to the always-on behaviour: "
                     "--dyn-budget-activate=inventory tightens only when rv15 > sigma_ref and |position|/inventory_limit "
                     ">= --dyn-budget-activate-inv-frac (default 0.5; 0 to 1), else s=1 with L_eff=L0 and C_eff=C0, and "
                     "--dyn-budget-keep-skew-at-l0 (the capitalised --dyn-budget-keep-skew-at-L0 is accepted as an alias) "
                     "keeps the skew denominator at the configured comfort (C_eff=C0, UP z=q/50) while only L_eff "
                     "scales; the owner-P1 skew curve (replay-only, default linear = the recorded arithmetic): "
                     "--skew-curve=linear|convex|stepped applies f(u) to the inventory ratio u = position/comfort in "
                     "the inventory shift (convex f(u)=sign(u)*|u|^P with --skew-power=P; stepped "
                     "f(u)=sign(u)*max(0,|u|-K)/(1-K) with --skew-knee-frac=K; linear f(u)=u), I3-aware via C_eff and "
                     "refused outside l2_replay; --linear-skew-off zeroes only the proportional inventory shift and "
                     "keeps the A-S time-decay term, with the comfort denominator unchanged; "
                     "--onesided-inventory-frac=F stops the adding side at F of the inventory cap; "
                     "--layer-gate-pos-frac=F (replay-only) skips the adding side's extra layers once "
                     "|position|/inventory_limit >= F while its primary quote stays, and the inventory-aging phases "
                     "work the carried position on the age since the last reduction (aging_add_stop_s/mode and the clocks/budget below are live keys; --aging-walk-s/--aging-taker-s stay replay-only): --aging-add-stop-s=S "
                     "silences the adding side after S s, --aging-add-stop-mode=hard|soft (replay-only, default hard = "
                     "that silence) makes soft replace the age>=S silence with the A1 v3.1 taper "
                     "m=clamp((1-u)^P, min_lot/base_clip, 1) on the adding side (u=|position|/L0_eff, normalized u "
                     "under --usd-cap-k; P=--clip-taper-p; m=1 at age<S; no silence; closing side full; soft needs "
                     "--aging-add-stop-s>0 and --clip-taper-p>0), --aging-walk-s=S walks the closing side in by --hold-skew-ticks "
                     "after S s, --aging-taker-s=S sends reduce-only IOC taker slices at the touch after S s of at most "
                     "--aging-taker-slice-ct contracts (0 = the whole room), filled at the taker fee (--taker-fee-bps=R "
                     "overrides the venue's taker rate for a sensitivity run); the NES native Phase 0 clocks and position-time budget "
                     "(replay-only, default off; not live keys): --aging-add-stop-min-adverse-bps=B makes the add-stop "
                     "a conjunction with -open_pnl_bps()>=B, --aging-add-stop-diffusion-k=K replaces the threshold with "
                     "tau*_s=clamp(60*K*(d_eff/sigma_min)^2, --aging-add-stop-min-s=60, --aging-add-stop-max-s=1800) "
                     "(sigma_min=sigma_short*sqrt(60); warm-up fallback 300 s; needs --quote-distance-bps>0), "
                     "--aging-add-stop-tick-scale=linear|sqrt scales tau0 by f(max(1, d_actual/--quote-distance-bps)) "
                     "with d_actual=max(min_ticks,round(quote_distance_bps/tick_bps))*tick_bps (min_ticks 2, or 1 "
                     "under --venue-tick-size; needs --aging-add-stop-s>0 and "
                     "--quote-distance-bps>0; tau_max=--aging-add-stop-max-s; one threshold clock only), "
                     "--aging-add-stop-clock=wall|activity scales the aging clock by the turnover rate; the "
                     "position-time budget --aging-budget-u-s=B_u>0 integrates b=integral(u d(clock)) since the last "
                     "reduction/open with u=|position|/risk_limit() clamped to [0,1] over --aging-budget-clock="
                     "wall|tick|activity (tick uses --aging-budget-tick-scale=linear|sqrt and the same d_actual/"
                     "quote-distance ratio, rate=1/f; activity uses the turnover rate): while b<B_u the adding side is "
                     "tapered by m=max(m_min, 1-(b/B_u)^--aging-budget-taper-p) (default p=2; --aging-budget-taper-min="
                     "M is a contracts floor, 0=none; m_min=min(1,M/base_clip)), and at b>=B_u the adding side is "
                     "hard-sealed until the anchor resets (a reduction); closing side unchanged; the turnover clock's "
                     "parameters are --aging-activity-short-s=60, --aging-activity-median-s=900, --aging-activity-lo="
                     "0.25, --aging-activity-hi=4.0 (short-window traded notional / rolling median of short-window "
                     "buckets; r=clamp(ratio,lo,hi)); the attack/defence offline-re-design arms are "
                     "replay-only and default off: --clip-taper-p=P (M2a) scales the adding-side clip by (1-|position|/L0)^P "
                     "with the closing side at 100%; --layer-frac=F (M4) splits Base's per-side total T=2*clip into "
                     "L1=round(F*T) at the primary price and L2=T-L1 at the layer-1 price (F=0.50 reproduces Base); and the "
                     "state-conditional exit (M3) enters when |position|/L0 >= --state-taker-u-safe and the market state is "
                     "active (rv15 >= --state-taker-rv-mult*27.5 bps/sqrt(min), the #4 retreat, or |mid change over "
                     "--state-taker-move-window-s| >= --state-taker-move-ticks ticks), silences the adding side and walks the "
                     "closing side in --state-taker-passive-ticks while latched, then after --state-taker-t s sends reduce-only "
                     "IOC slices of min(room, round(--state-taker-slice-frac*L0)) at touch -/+ --state-taker-walk-ticks ticks "
                     "(the matcher walks the displayed ladder; taker fee 5 bps) until flat or the state clears; "
                     "the P1-1 arms are replay-only and default off: --close-give-ct-on=N with --close-give-ct-off=M "
                     "and --close-give-ticks=T compresses the closing side's primary quote to at most T ticks behind "
                     "its touch once |position| reaches N contracts, staying active until |position| falls below M "
                     "(M=0 releases below N), leaving the adding side untouched; --cancel-adds-ct-on=N with "
                     "--cancel-adds-ct-off=M cancels the adding side's working orders (L1+L2 and any in-flight) and "
                     "withholds new adding quotes on the same hysteresis, never cancelling the closing side; "
                     "--high-price-short-cap=PRICE:FRAC caps the sell side at -FRAC of "
                     "the inventory limit while the reference price is strictly above PRICE (a binary high-probability "
                     "tail; replay-only; --high-price-short-cap-dwell-ms=N turns the cap on only after the price has "
                     "stayed strictly above PRICE for N ms, 0 = instantaneous), and --throttle-adverse-bps=X cuts the "
                     "adding side's size to "
                     "--throttle-units=U (zero pauses it) once the carried position is marked against us by X basis "
                     "points and leaves the closing side at its full size; --layer-step-bps=D sets the step between extra layers in basis "
                     "points of the reference price, where one tick a layer would put them on almost the same price; "
                     "--amend-instead-of-cancel moves a quote in place instead of pulling it and placing it again: a "
                     "maker's primary quote, or the execution line's resting child following the near touch; the "
                     "venue takes it in one round trip where the pair takes two (83.2 against 163.1 ms p50) and this "
                     "replay's engine moves the order in place, landing it at the back of the level it moves to, and "
                     "--amend-deadband-ticks=N is how far the target must move before that amend fires (2.0 by "
                     "default for the maker's retreat, 1.0 for the execution peg); --amend-on-toxicity amends only "
                     "while the book is toxic -- the mid ranging past the active jump ruler inside --jump-window-ms, or the flow "
                     "past --toxicity-imbalance=F -- and keeps the cancel path while it is calm; "
                     "--wind-down-skew-minutes=M with --wind-down-end=HH:MM (a UTC clock) walks the closing side in by "
                     "--wind-down-skew-ticks=T (one by default) over the last M minutes and stops the adding side, so "
                     "the residual is worked by the market rather than crossed, and --wind-down-adverse-bps=X starts it "
                     "only when the tail is marked against us by at least X; --as-skew-bps=B with --session-start=HH:MM "
                     "(and the same --wind-down-end) leans both quotes against the carried position by B bps at full "
                     "inventory and a full session remaining, relaxing to nothing at the close -- Avellaneda-Stoikov's "
                     "(T - t) clock, one dimension because the greeks are folded into B; the replay-only tick-scaled "
                     "ruler --as-skew-ticks=N sets the same skew as N ticks at the view's reference mid (N*tick_bps in "
                     "bps; takes the same clock, outward rounding and inward-round switch; exclusive with --as-skew-bps; "
                     "precedence over a schedule-row skew while named); "
                     "--as-skew-steady keeps a 24/7 seat on a constant tau, --as-skew-vol-scale-ref=R scales B by "
                     "clamp((sigma_local/R)^2, 0.5, 2.5) from the flow speed in ticks/s (or --as-skew-vol-scale-ref-bps=D "
                     "for the same reference as physical bps/s; name one ruler) and --as-skew-inward-round moves the "
                     "closing side a whole tick in at 0.3 of a tick; --depth-depletion-pct=P with --depth-depletion-ticks=N and "
                     "--depth-depletion-ttl-ms=T retreats one side by N ticks for T ms when its top-five depth falls P "
                     "percent inside 500 ms (the sweep's pre-warning; the other side stays); "
                     "--volume-skew=<percent>:<scale>,... scales the adding side's new quotes by the band the carried "
                     "inventory has crossed (the large-tick volume control; empty is off); "
                     "--ml-toxicity-quantile=<0|1|2|5> arms the frozen GBDT-B toxicity gate at the cal top "
                     "1%/2%/5% threshold with --ml-toxicity-ticks=N and --ml-toxicity-ttl-ms=T (the M2 replay arms; "
                     "the #4's 2 ticks/300 ms action by default, replay-only until the screening passes); "
                     "--ml-toxicity-per-view evaluates that gate at every view instead of the training grid's 100 ms "
                     "(the S0 cadence arm; the model and the thresholds are unchanged); "
                     "--ml-toxicity-inventory-frac=F (>0, <=1) arms the S1 inventory asymmetry: beyond F of the cap the "
                     "gate retreats only the exposure-increasing side, the reducing side only on the top 0.5% score; "
                     "--ml-toxicity-model=<1|2> picks the frozen model: 1 the M2 GBDT-B, 2 the S2 cost-weighted refit; "
                     "--ml-toxicity-band=<lo>:<hi> (with --ml-toxicity-extreme-taker=F) arms the S3 conditional vote: "
                     "the model fires only inside that depth-drop band, and below it only on the top-0.5% score with "
                     "the taker flow extreme; --dump-ml-features=PREFIX (replay-only) writes one CSV row per view of "
                     "the 17-dim feature assembly the gate reads (with the mid, the tick bps and the #4 latches) for "
                     "the ML v2 panel, one row every --dump-ml-every=N views (default 1); "
                     "--ml-toxicity-flat-model=PATH (replay-only) loads the v2 walk-forward's external bundle at "
                     "startup -- every fold's trees, its half-open window and the fold's per-instrument tau -- and the "
                     "gate scores with it (a retrain is a bundle swap, not a rebuild); "
                     "--runtime-json=PATH is where a live session writes its runtime state (regime, parameters, position, schedule hash, "
                     "next boundary, halted latch) for the health check; "
                     "--schedule=`<start>-<stop>,<mode>,<clip>,<cap>,<spread>,<skew>` rows joined by ';' is the "
                     "seat's regime table, a tiling of the UTC day whose state machine is the Phase 5a engine "
                     "increment (parsed and validated here, applied by no run yet); --max-hold-seconds=S with "
                      "--hold-skew-ticks=T walks the closing side in by T ticks once a position has been carried for S "
                      "seconds -- the hold-timer that sheds a stale tail before its carry keeps compounding; "
                     "--warmup-trades=N (default 16) and --warmup-max-wait-s=T (default 0 = off) set the active_l2 "
                     "warmup: it quotes after N trade events and 2 valid views, or with T>0 after T seconds of view "
                     "clock since the reset/first valid view while still requiring 2 valid views; while warming the "
                     "heartbeat says state=warmup with strategy_warming=1 warmup_trades=x/N warmup_views=y/2; "
                     "--max-depth-ratio=F caps each quote rung at "
                     "F of the same side's displayed touch size and --depth-ladder-max=N splits a larger quote into N rungs "
                     "one tick behind each other; --pause-ticks-per-second=D sets "
                     "the active halt's threshold, which is 9.0 ticks a second and always on, so a large value is what "
                     "turns it off, and --pause-bps-per-second=B is the same halt in basis points a second converted at "
                     "the current mid, which is the form one threshold can carry between instruments; the two forms are "
                     "mutually exclusive -- a run names one ruler; --pause-floor-bps=F (replay-only) is a bps/s floor "
                     "under the tick ruler -- the halt fires at max(ticks/s at the mid, F) bps/s, so a coarse-tick "
                     "instrument keeps its larger tick threshold and a fine-tick one is floored at F; it needs the tick "
                     "ruler, not --pause-bps-per-second; --inv-above-frac=F samples the position against F of "
                     "the inventory cap on every event and prints how long it sat at or above it and the marked PnL it "
                     "accrued there (0, the default, measures nothing)\n";
        std::cerr << "   V2 DAS (replay-only, default off; no live key): the depth-adaptive sizing arm. Generic DAS "
                     "(--v2-das-levels=K --v2-das-target-frac=F --v2-das-target-floor-usd=U --v2-das-target-cap-usd=U "
                     "--v2-das-lmax-frac=F --v2-das-lmax-floor-usd=U --v2-das-lmax-cap-usd=U --v2-das-turnover-window-s=S "
                     "--v2-das-turnover-ref=R --v2-das-turnover-exp=P --v2-das-turnover-floor=F --v2-das-turnover-cap=F) "
                     "sizes the target and L_max in USD from top-k depth and rolling turnover; armed only when both "
                     "fractions are set and needs --target-notional-usd and --usd-cap-k. H2 is the dimensionless "
                     "risk/exposure normalizer (--v2-das-h2=1) with 60 s robust depth (--v2-das-depth-window-s=S "
                     "--v2-das-depth-min-samples=N), rate-limited L_max (--v2-das-lmax-rate-up-per-s=R "
                     "--v2-das-lmax-rate-down-per-s=R) and exposure headroom (--v2-das-exposure-headroom-frac=F). H2b "
                     "(adds --v2-das-h2b=1) makes target = L_max_eff/K and cancels resting adds when the room binds; H2c "
                     "adds the floor (--v2-das-h2b-floor-frac=F) and the 60 s drop cap (--v2-das-h2b-drop-cap-frac=F). "
                     "The C1R2C candidate is --v2-das-h2=1 --v2-das-h2b=1 --v2-das-lmax-frac=0.12 "
                     "--v2-das-h2b-drop-cap-frac=0.25; default-off runs are bit-identical\n";
        std::cerr << "   signal: --signal-mode=baseline|depth|micro|flow|depth_noguard (active_l2) picks the reference "
                     "price; depth_noguard is the depth head with the flow guards off, the forward candidate's mode "
                     "the quotes are centred on -- the plain mid (baseline), the depth-imbalance-shifted mid "
                     "(depth), the size-weighted microprice (micro), or the production flow reference (flow, the "
                     "default: the microprice plus the depth and trade shifts); --log-fair-ref (log-only, default "
                     "off) appends that reference to each [I1] line as fair_ref, fair_shift_ticks and fair_imb\n";
        std::cerr << "   depth: --depth-levels=N (1-50, default 5) is how many book levels the depth imbalance sums; "
                     "--depth-shift-bps=D replaces the fixed 2-tick depth shift with D basis points of the reference "
                     "price, so one signal travels across tick regimes\n";
        std::cerr << "   inventory tier: --inventory-tier-frac=F (0-1, off by default) and --inventory-tier-bps=B step the "
                     "quote center B basis points toward the reducing side when |position|/cap reaches F -- the "
                     "state-conditional skew of the D2 UP 12:30-15:30 arm, replay-only\n";
        std::cerr << "   flow nowcast: --hawkes-tau-ms=T sets the taker intensity's exponential decay (100-60000 ms), "
                     "and --hawkes-ratio=R pulls the side the flow is hitting while its share exceeds R (0<R<=1; off by "
                     "default); --hawkes-move-bps=M conditions the pull on the 1 s mid return already exceeding M bps; "
                     "--hawkes-hold-ms=H cancels the pulled side on the crossing and re-quotes it after H ms\n";
        std::cerr << "   displayed imbalance: --obi-adverse-threshold=X (0<X<=1; off by default) places the thin "
                     "side's new quote --obi-adverse-ticks=T ticks further from the mid when the touch's depth "
                     "imbalance |bid_size-ask_size|/(bid_size+ask_size) is at or above X; it acts on quote placement "
                     "only, never as a cancel trigger; --obi-cancel-threshold=X (0 = off, 0<X<=1; replay-only) is the "
                     "B5 guard on the same touch imbalance: at or above X the at-risk side is cancelled and withheld "
                     "(imb>=X the ask, imb<=-X the bid), both adding and reducing quotes, with no hysteresis or "
                     "cooldown\n";
        std::cerr << "   flow bias: --single-sided-enter=W --single-sided-exit=W2 pause the side the recent trade "
                     "imbalance is hitting when it reaches W one-sided, and resume it below W2 (the hysteresis band; "
                     "off by default)\n";
        std::cerr << "   wall gate: --wall-gate-ms=N makes the depth reference count a book level only after it has "
                     "stood for N ms, --wall-gate-binary=on|off zeroes a young level instead of weighting it by its "
                     "age, and --wall-gate-norm=raw|credible (default credible) normalises the gated imbalance by the "
                     "raw depth sum so the gate can only damp it; 0/off is every recorded run\n";
        std::cerr << "   guards: --flow-guard=on|off, --trade-window=N and --toxicity-flow-threshold=X set the trade-flow "
                     "guards on active_l2; the defaults are on/16/0.65, so a run that names none reproduces the recorded "
                     "set\n";
        app_config_gen::print_live_help("limits", std::cerr);
        app_config_gen::print_live_help("risk", std::cerr);
        std::cerr << "   capacity: --participation-limit=X caps one aggressive external-BBO fill at X of the "
                     "displayed best size; 1.0 is off, and the execution price remains the touch\n";
        std::cerr << "   time in force: --time-in-force=gtc|ioc|fok applies to every strategy order; gtc is "
                     "the default, ioc cancels any immediate remainder, and fok cancels without trading "
                     "unless the whole quantity is available; --post-only is the venue's side of the same "
                     "question: an order that would trade on arrival is cancelled instead, so a quote that "
                     "arrived after the market went through it pays nothing rather than the taker rate\n";
        std::cerr << "   trend: --trend-params=FAST,SLOW,ENTRY_TICKS,EXIT_TICKS,STOP_TICKS[,COOLDOWN_VIEWS"
                     "[,HOLDING_VIEWS]] sets the non-market-making signal; the view counts are decisions and "
                     "the bands are ticks\n";
        std::cerr << "   trend entry: --trend-entry=side=touch|own[,ticks=N][,max_age=VIEWS][,cooldown=VIEWS] prices "
                     "that line's clip on our own side of the book so it rests and pays the maker rate; an entry "
                     "older than max_age views is cancelled and the next one waits cooldown views\n";
        std::cerr << "   trend signal: --trend-signal=ewma|burst picks the source -- the recorded fast/slow cross, or a "
                     "mid range of `--trend-burst=ticks=T,window_ms=W,obi=F,hold=VIEWS` inside W milliseconds of book "
                     "time that the displayed-depth imbalance (F of one side, the same sign) agrees with\n";
        std::cerr << "   strategy: ";
        for (const std::string_view name : kStrategyNames)
        {
            if (name != kStrategyNames.front()) std::cerr << " | ";
            std::cerr << name;
            if (name == kDefaultStrategyName) std::cerr << " (default)";
        }
        std::cerr << "\n";
        std::cerr << "   queue_model: prorata (default, calibrated) | lumpy (same mean, real variance) | "
                     "conservative (lower bound) | optimistic (upper bound)\n";
        std::cerr << "   queue: --queue-chunks=N is how many chunks a level decrease is split into when the "
                     "lumpy model draws from it, and --queue-seed=N is that generator's seed, fixed by "
                     "default so a lumpy run is reproducible\n";
        std::cerr << "   arrival: --arrival-share=X sets the share of the displayed size a new quote "
                     "starts behind; 1.0 is FIFO\n";
        std::cerr << "   funding: --funding-rates=FILE applies the instrument's funding history as the "
                     "replay passes each settlement, reported as a [FUNDING] line\n";
        std::cerr << "   schedule: --fee-schedule=KEY=VALUE[,KEY=VALUE] (l2_replay) prices a run under a "
                     "broker's own schedule, where the keys are min (a floor per order, in USD), regulatory "
                     "(a fraction of the proceeds of a sale), clearing and audit (USD a share on every "
                     "execution), rebate (USD a share of credit for adding liquidity) and commission (USD a "
                     "share instead of the instrument's own, for a broker's monthly volume tier); every one of "
                     "them is zero unless named, and the [Mode] line reports the terms in force";
        std::cerr << "\n";
        std::cerr << "   fees: --maker-fee-rate=R replaces the venue's maker rate for a sensitivity "
                     "measurement, and the run reports it in the [Mode] line\n";
        app_config_gen::print_live_help("gate", std::cerr);
        std::cerr << "   metrics: --metrics samples the marked equity once per 60-second bucket and reports "
                     "[PERFORMANCE]: drawdown, its duration, annualized volatility, Sharpe, Sortino and "
                     "Calmar\n";
        std::cerr << "   horizon: --markout-horizon=N resolves the fill markouts and the implementation "
                     "shortfall at N quote cycles instead of the default 5\n";
        std::cerr << "   execution: --parent=SIDE:QUANTITY:SECONDS (l2_replay, execution_l2) works one parent "
                     "order instead of quoting; --algo=market|twap:N|pov:X picks the schedule, "
                     "--algo-entry=cross|post:SECONDS picks how a slice is sent, and the run reports "
                     "[EXECUTION_ALGO]\n";
        std::cerr << "   band: --flatten-band=N (l2_replay) reduces a position above N units with a taker "
                     "order at the touch instead of carrying it into the final mark\n";
        std::cerr << "   settle: --settle-residual prices the leftover position's handover -- the far side of the "
                     "touch, --settle-slippage-ticks (default 1) past it, and --settle-taker-bps (default 5) of "
                     "taker fee -- and prints [SETTLE] beside the marked [PNL]; one book only, and off by default "
                     "so no recorded line moves\n";
        app_config_gen::print_live_help("exit", std::cerr);
        std::cerr << "   record: --record=PREFIX (l2_replay) writes PREFIX_trades.csv and "
                     "PREFIX_depth.csv in the replay shapes, so the stream this run was fed can be "
                     "replayed again\n";
        std::cerr << "   trace: --trace-order=N reports the pipeline's per-order hints for order N, which "
                     "is how one order's decisions are read back\n";
        std::cerr << "   threads: --feed-thread (l2_replay) reads on its own thread and hands each "
                     "event to the strategy thread over a ring, reporting the hand-off as a "
                     "[LATENCY] line; --ring-capacity=N sizes that ring (default 4096)\n";
        app_config_gen::print_live_help("latency", std::cerr);
        std::cerr << "   broker: --paper-broker (l2_replay) puts a broker between the strategy and the "
                     "venue that keeps its own statement and reports [BROKER] and [RECON]; "
                     "--broker-reject-every=N refuses every Nth order, --broker-partial-every=N splits "
                     "every Nth fill, --broker-drop-every=N withholds every Nth fill from the strategy, "
                     "and --broker-outage-after=N with --broker-outage-holds=M holds the next M orders "
                     "while the venue is unreachable\n";
        std::cerr << "   gateway: --order-gateway (l2_replay) puts the client side of the order path "
                     "outside the broker, reports [GATEWAY], and keeps the run's own record of every "
                     "order from submission to answer; --gateway-ack-timeout-us=N counts an order the "
                     "venue has not answered within N microseconds of market time, and "
                     "--gateway-retry-timeouts sends a timed-out order again under the same client id, "
                     "which the venue refuses as a duplicate\n";
        std::cerr << "   --help prints this text\n";
}

namespace
{
bool schedule_clock(std::string_view text, int& minutes)
{
    const std::size_t colon = text.find(':');
    if (colon == std::string_view::npos || colon == 0 || colon + 1 >= text.size() || text.size() - colon - 1 != 2)
    {
        return false;
    }
    const std::string hour(text.substr(0, colon));
    const std::string minute(text.substr(colon + 1));
    if (hour.size() > 2 || !std::isdigit(static_cast<unsigned char>(hour[0])) ||
        !std::isdigit(static_cast<unsigned char>(minute[0])))
    {
        return false;
    }
    const int h = std::stoi(hour);
    const int m = std::stoi(minute);
    if (h < 0 || h > 24 || m < 0 || m > 59 || (h == 24 && m != 0))
    {
        return false;
    }
    minutes = h * 60 + m;
    return true;
}
}  // namespace

bool parse_schedule(std::string_view text, std::vector<ScheduleRow>& rows, std::string& error)
{
    rows.clear();
    std::size_t begin = 0;
    while (begin <= text.size())
    {
        const std::size_t semi = text.find(';', begin);
        const std::string_view row_text =
            text.substr(begin, semi == std::string_view::npos ? std::string_view::npos : semi - begin);
        if (row_text.empty())
        {
            error = "--schedule has an empty row";
            return false;
        }
        std::string fields[6];
        std::size_t start = 0;
        int count = 0;
        while (start <= row_text.size() && count < 6)
        {
            const std::size_t comma = row_text.find(',', start);
            fields[count++] = std::string(
                row_text.substr(start, comma == std::string_view::npos ? std::string_view::npos : comma - start));
            if (comma == std::string_view::npos)
            {
                break;
            }
            start = comma + 1;
        }
        if (count != 6)
        {
            error = "--schedule row '" + std::string(row_text) +
                    "' is not `<start>-<stop>,<mode>,<clip>,<cap>,<spread>,<skew>`";
            return false;
        }
        ScheduleRow row;
        const std::size_t dash = fields[0].find('-');
        if (dash == std::string::npos || !schedule_clock(std::string_view(fields[0]).substr(0, dash), row.start_minute) ||
            !schedule_clock(std::string_view(fields[0]).substr(dash + 1), row.stop_minute) ||
            row.stop_minute <= row.start_minute)
        {
            error = "--schedule row '" + fields[0] + "' does not go forward from `<start>` to `<stop>` (24:00 is the day's end)";
            return false;
        }
        row.mode = fields[1];
        if (row.mode != "active" && row.mode != "reduce_only" && row.mode != "wind_down" && row.mode != "standby")
        {
            error = "--schedule mode '" + row.mode + "' is not one of active, reduce_only, wind_down, standby";
            return false;
        }
        try
        {
            row.order_size = static_cast<uint64_t>(std::stoull(fields[2]));
            row.inventory_limit = static_cast<uint64_t>(std::stoull(fields[3]));
            row.spread_ticks = std::stod(fields[4]);
            row.skew_bps = std::stod(fields[5]);
        }
        catch (const std::exception&)
        {
            error = "--schedule row '" + fields[0] + "' carries a non-numeric clip, cap, spread or skew";
            return false;
        }
        if (row.spread_ticks < 0.0 || row.skew_bps < 0.0)
        {
            error = "--schedule row '" + fields[0] + "' has a negative spread or skew";
            return false;
        }
        rows.push_back(row);
        if (semi == std::string_view::npos)
        {
            break;
        }
        begin = semi + 1;
    }
    std::sort(rows.begin(), rows.end(),
              [](const ScheduleRow& a, const ScheduleRow& b) { return a.start_minute < b.start_minute; });
    if (rows.empty() || rows.front().start_minute != 0)
    {
        error = "--schedule must start at 00:00: the table is a tiling of the UTC day";
        return false;
    }
    for (std::size_t i = 1; i < rows.size(); ++i)
    {
        if (rows[i - 1].stop_minute != rows[i].start_minute)
        {
            error = "--schedule has a gap or an overlap between " +
                    std::to_string(rows[i - 1].stop_minute / 60) + ":" +
                    std::to_string(rows[i - 1].stop_minute % 60) + " and a row starting at " +
                    std::to_string(rows[i].start_minute / 60) + ":" + std::to_string(rows[i].start_minute % 60);
            return false;
        }
    }
    if (rows.back().stop_minute != 24 * 60)
    {
        error = "--schedule must end at 24:00: the table is a tiling of the UTC day";
        return false;
    }
    return true;
}

bool parse_config(int argc, char** argv, AppConfig& cfg, std::string& error)
{
    if (argc == 2 && std::string(argv[1]) == "--help") return false;
    // A reused AppConfig must not carry the previous parse's warnings or explicit-flag marks into this one.
    cfg.warnings.clear();
    cfg.pause_ticks_per_second_set = false;
    cfg.depth_ladder_max_set = false;

    const std::string mode = argc >= 2 ? argv[1] : "csv";
    if (mode == "csv")
        cfg.mode = AppMode::LegacyCsv;
    else if (mode == "udp")
        cfg.mode = AppMode::LegacyUdp;
    else if (mode == "replay")
        cfg.mode = AppMode::Replay;
    else if (mode == "l2_replay")
        cfg.mode = AppMode::L2Replay;
    else if (mode == "carry")
        cfg.mode = AppMode::Carry;
    else if (mode == "ws")
        cfg.mode = AppMode::WebSocket;
    else
    {
        error = "mode must be 'csv', 'udp', 'replay', 'l2_replay', 'ws', or 'carry'";
        return false;
    }

    // The two L2 delivery modes. They share every optional flag, the book, the engine, the recorder
    // and the paper broker; they differ only in whether the readers come from files or from a socket,
    // which is why the flag block below treats them as one family rather than naming each flag twice.
    const bool is_l2_family =
        cfg.mode == AppMode::L2Replay || cfg.mode == AppMode::WebSocket;

    if (cfg.mode == AppMode::Replay || is_l2_family)
    {
        // The optional positional arguments differ between the two sources -- a replay takes two files
        // and a symbol, a live session a host:port and a symbol -- so they are parsed here, and every
        // optional flag after them is parsed once, below, for both.
        int first_optional_flag = 0;
        if (cfg.mode == AppMode::WebSocket)
        {
            // ws <host:port> <symbol> [strategy] [quantity_scale] [queue_model]
            if (argc < 4)
            {
                error = "ws requires a host:port endpoint and a symbol";
                return false;
            }
            const std::string endpoint = argv[2];
            const std::size_t colon = endpoint.find(':');
            if (colon == std::string::npos || colon == 0 || colon + 1 >= endpoint.size())
            {
                error = "ws endpoint must be host:port";
                return false;
            }
            cfg.ws_host = endpoint.substr(0, colon);
            int port = 0;
            if (!parse_integer(endpoint.substr(colon + 1), port) || port < 1 || port > 65535)
            {
                error = "ws port must be an integer from 1 to 65535";
                return false;
            }
            cfg.ws_port = static_cast<uint16_t>(port);
            cfg.path_or_port = endpoint;  // kept for the runtime header and the [WS] line
            cfg.symbol = argv[3];
            if (cfg.symbol.empty())
            {
                error = "ws symbol cannot be empty";
                return false;
            }
            first_optional_flag = 4;
            if (argc >= 5 && argv[4][0] != '-')
            {
                cfg.strategy_name = argv[4];
                first_optional_flag = 5;
            }
            if (argc >= 6 && argv[5][0] != '-')
            {
                if (!parse_unsigned(argv[5], cfg.quantity_scale) || cfg.quantity_scale == 0)
                {
                    error = "quantity scale must be a positive integer";
                    return false;
                }
                first_optional_flag = 6;
            }
            if (argc >= 7 && argv[6][0] != '-')
            {
                if (!parse_queue_model(argv[6], cfg.queue_model))
                {
                    error = "queue model must be conservative, prorata, lumpy, or optimistic";
                    return false;
                }
                first_optional_flag = 7;
            }
        }
        else
        {
            // No upper bound on the argument count: every optional flag is validated as it is parsed,
            // so capping the total only rejected valid commands with a misleading message once the
            // flags multiplied, which is exactly what happened when two were added at once.
            if (argc < 5)
            {
                error = "replay requires trade file, market-state file, and symbol";
                return false;
            }
            cfg.path_or_port = argv[2];
            cfg.quotes_path = argv[3];
            cfg.symbol = argv[4];
            if (!std::filesystem::is_regular_file(to_abs_path(cfg.path_or_port)) ||
                !std::filesystem::is_regular_file(to_abs_path(cfg.quotes_path)))
            {
                error = "replay input file does not exist";
                return false;
            }
            if (argc >= 6 && (!parse_integer(argv[5], cfg.delay) || cfg.delay < 0))
            {
                error = "delay must be a non-negative integer";
                return false;
            }
            if (argc >= 7) cfg.strategy_name = argv[6];
            if (argc >= 8 &&
                (!parse_unsigned(argv[7], cfg.quantity_scale) || cfg.quantity_scale == 0))
            {
                error = "quantity scale must be a positive integer";
                return false;
            }
            if (argc >= 8) cfg.has_quantity_scale = true;
            // The queue model is optional, so an argument starting with -- is a flag rather than a
            // model name. Without this, `... active_l2 1 --fast-validation` was read as the model
            // being \"--fast-validation\" and failed, which made the optional positional impossible to
            // omit.
            first_optional_flag = 8;
            if (argc >= 9 && argv[8][0] != '-')
            {
                if (!parse_queue_model(argv[8], cfg.queue_model))
                {
                    error = "queue model must be conservative, prorata, lumpy, or optimistic";
                    return false;
                }
                first_optional_flag = 9;
            }
        }
        // The broker's faults are all "every Nth order or fill" counts, so one parser serves them. Each
        // needs the broker itself: without it the number would be silently ignored, which is worse than
        // being refused.
        const auto parse_fault_count = [&cfg, &error, is_l2_family](const std::string& flag,
                                                                    std::string_view prefix,
                                                                    const char* name,
                                                                    uint64_t& target) -> bool
        {
            if (!is_l2_family)
            {
                error = std::string(name) + " is an l2_replay or ws flag, beside --paper-broker";
                return false;
            }
            uint64_t count = 0;
            if (!parse_unsigned(flag.substr(prefix.size()), count) || count == 0)
            {
                error = std::string(name) + " must be a positive integer";
                return false;
            }
            target = count;
            return true;
        };
        // Chain 1's two multiplier overrides are only meaningful with --usd-cap-k: remember whether they were named so
        // an override without the cap is refused rather than silently doing nothing (the default equals the value).
        for (int argument = first_optional_flag; argument < argc; ++argument)
        {
            const std::string flag = argv[argument];
            // The two generated flags whose defaults are the engine's own values: record that the run named them, so
            // the validation below can tell an explicit "0" or a defaulted 9.0 / 4 from an actual second ruler or an
            // incomplete depth ladder (D4/D5).
            if (flag.compare(0, kPauseTicksPrefix.size(), kPauseTicksPrefix) == 0)
                cfg.pause_ticks_per_second_set = true;
            if (flag.compare(0, kDepthLadderMaxPrefix.size(), kDepthLadderMaxPrefix) == 0)
                cfg.depth_ladder_max_set = true;
            // The live keys that are flags are one generated table (`config/params_schema.yaml` ->
            // app_config_gen.h): a switch is matched whole, a value flag carries everything after `<flag>=`, and its
            // range check is the parser's own sentence. A refusal returns false, except where the hand-written branch
            // recorded the error and kept parsing (the table returns ErrorSet for those).
            if (const app_config_gen::LiveFlag* live = app_config_gen::find_live_flag(flag))
            {
                const app_config_gen::SetResult result =
                    app_config_gen::apply_live_flag(*live, cfg, flag, error);
                if (result == app_config_gen::SetResult::Refused) return false;
                continue;
            }
            if (flag.compare(0, kVenueTickSizePrefix.size(), kVenueTickSizePrefix) == 0)
            {
                const std::string value = flag.substr(kVenueTickSizePrefix.size());
                std::istringstream stream(value);
                double tick = 0.0;
                if (!(stream >> tick) || !(tick > 0.0) || !std::isfinite(tick))
                {
                    error = "--venue-tick-size must be a positive finite price increment (e.g. 0.00001)";
                    return false;
                }
                cfg.has_venue_tick_size = true;
                cfg.venue_tick_size = tick;
            }
            else if (flag == kVenueTickAckFlag)
                cfg.venue_tick_ack = true;
            else if (flag == "--no-output")
                cfg.discard_output = true;
            else if (flag.compare(0, kCalibPrefix.size(), kCalibPrefix) == 0)
            {
                const std::string value = flag.substr(kCalibPrefix.size());
                if (value != "auto" && value != "off" && value != "require")
                {
                    error = "calib: --calib must be auto, off or require";
                    return false;
                }
                cfg.calib_mode = value;
            }
            else if (flag.compare(0, kCalibConfigPrefix.size(), kCalibConfigPrefix) == 0)
                cfg.calib_config = flag.substr(kCalibConfigPrefix.size());
            else if (flag.compare(0, kCalibHashPrefix.size(), kCalibHashPrefix) == 0)
                cfg.calib_expected_hash = flag.substr(kCalibHashPrefix.size());
            else if (flag.compare(0, kSymbolBPrefix.size(), kSymbolBPrefix) == 0)
                cfg.symbol_b = flag.substr(kSymbolBPrefix.size());
            else if (flag.compare(0, kTradesBPrefix.size(), kTradesBPrefix) == 0)
                cfg.trades_b_path = flag.substr(kTradesBPrefix.size());
            else if (flag.compare(0, kDepthBPrefix.size(), kDepthBPrefix) == 0)
                cfg.depth_b_path = flag.substr(kDepthBPrefix.size());
            else if (flag.compare(0, kSnapshotInPrefix.size(), kSnapshotInPrefix) == 0)
                cfg.snapshot_in_path = flag.substr(kSnapshotInPrefix.size());
            else if (flag.compare(0, kReplayOrdersPrefix.size(), kReplayOrdersPrefix) == 0)
                cfg.order_replay_path = flag.substr(kReplayOrdersPrefix.size());
            else if (flag == kMetricsFlag)
                cfg.metrics = true;
            else if (flag == kLogFairRefFlag || flag.compare(0, kLogFairRefFlag.size(), kLogFairRefFlag) == 0)
            {
                if (!parse_switch(flag, kLogFairRefFlag, cfg.log_fair_ref, error)) return false;
            }
            else if (flag == kContinuousReplayFlag ||
                     flag.compare(0, kContinuousReplayFlag.size(), kContinuousReplayFlag) == 0)
            {
                if (!parse_switch(flag, kContinuousReplayFlag, cfg.continuous_replay, error)) return false;
            }
            else if (flag.compare(0, kMarkoutHorizonPrefix.size(), kMarkoutHorizonPrefix) == 0)
            {
                uint64_t cycles = 0;
                if (!parse_unsigned(flag.substr(kMarkoutHorizonPrefix.size()), cycles) || cycles == 0)
                {
                    error = "--markout-horizon must be a positive integer";
                    return false;
                }
                cfg.markout_horizon = cycles;
            }
            else if (flag.compare(0, kParentPrefix.size(), kParentPrefix) == 0)
            {
                // SIDE:QUANTITY:SECONDS in one token, because the three numbers are one decision: a side
                // without a size or a size without a deadline is not a parent order.
                const std::string value = flag.substr(kParentPrefix.size());
                const std::size_t first = value.find(':');
                const std::size_t second =
                    first == std::string::npos ? std::string::npos : value.find(':', first + 1);
                const std::string side_text =
                    first == std::string::npos ? value : value.substr(0, first);
                const std::string quantity_text = second == std::string::npos
                                                      ? std::string()
                                                      : value.substr(first + 1, second - first - 1);
                const std::string seconds_text =
                    second == std::string::npos ? std::string() : value.substr(second + 1);
                uint64_t quantity = 0;
                uint64_t seconds = 0;
                Side side = Side::Unknown;
                if (side_text == "buy")
                    side = Side::Buy;
                else if (side_text == "sell")
                    side = Side::Sell;
                if (side == Side::Unknown || !parse_unsigned(quantity_text, quantity) || quantity == 0 ||
                    !parse_unsigned(seconds_text, seconds) || seconds == 0)
                {
                    error = "--parent wants SIDE:QUANTITY:SECONDS, with a side of buy or sell and two positive "
                            "integers";
                    return false;
                }
                cfg.has_parent = true;
                cfg.parent_side = side;
                cfg.parent_quantity = quantity;
                cfg.parent_horizon_us = seconds * 1'000'000;
            }
            else if (flag.compare(0, kAlgoPrefix.size(), kAlgoPrefix) == 0)
            {
                // The schedule and its one parameter arrive in the same token, so a run cannot name a schedule
                // without the number it needs or pass a number to a schedule that has no use for it.
                const std::string value = flag.substr(kAlgoPrefix.size());
                const std::size_t colon = value.find(':');
                const std::string name = colon == std::string::npos ? value : value.substr(0, colon);
                const std::string param =
                    colon == std::string::npos ? std::string() : value.substr(colon + 1);
                if (name == "market")
                {
                    cfg.algo = "market";
                }
                else if (name == "twap")
                {
                    uint64_t slices = 0;
                    if (!parse_unsigned(param, slices) || slices == 0)
                    {
                        error = "--algo=twap wants a positive slice count, for example --algo=twap:10";
                        return false;
                    }
                    cfg.algo = "twap";
                    cfg.algo_slices = slices;
                }
                else if (name == "pov")
                {
                    double participation = 0.0;
                    std::istringstream stream(param);
                    if (!(stream >> participation) || participation <= 0.0 || participation > 1.0)
                    {
                        error = "--algo=pov wants a share of traded volume in (0, 1], for example --algo=pov:0.1";
                        return false;
                    }
                    cfg.algo = "pov";
                    cfg.algo_participation = participation;
                }
                else
                {
                    error = "--algo must be market, twap:N or pov:X";
                    return false;
                }
            }
            else if (flag.compare(0, kAlgoEntryPrefix.size(), kAlgoEntryPrefix) == 0)
            {
                // The entry and its one parameter, in the same token as the schedule: `cross` has none, and
                // `post` needs the timeout that decides when to give up waiting for the queue.
                const std::string value = flag.substr(kAlgoEntryPrefix.size());
                const std::size_t colon = value.find(':');
                const std::string name = colon == std::string::npos ? value : value.substr(0, colon);
                const std::string param =
                    colon == std::string::npos ? std::string() : value.substr(colon + 1);
                if (name == "cross")
                {
                    // Crossing has no parameter, and a number here would be silently ignored: refuse it the way
                    // every other flag refuses a shape it does not use.
                    if (!param.empty())
                    {
                        error = "--algo-entry=cross takes no parameter";
                        return false;
                    }
                    cfg.algo_entry = "cross";
                }
                else if (name == "post")
                {
                    uint64_t seconds = 0;
                    if (!parse_unsigned(param, seconds) || seconds == 0)
                    {
                        error = "--algo-entry=post wants a positive timeout in seconds, for example "
                                "--algo-entry=post:5";
                        return false;
                    }
                    cfg.algo_entry = "post";
                    cfg.algo_post_timeout_seconds = seconds;
                }
                else
                {
                    error = "--algo-entry must be cross or post:SECONDS";
                    return false;
                }
            }
            else if (flag.compare(0, kFlattenBandPrefix.size(), kFlattenBandPrefix) == 0)
            {
                uint64_t band = 0;
                if (!parse_unsigned(flag.substr(kFlattenBandPrefix.size()), band) || band == 0)
                {
                    error = "--flatten-band must be a positive integer";
                    return false;
                }
                cfg.flatten_band = static_cast<int64_t>(band);
            }
            else if (flag == "--fast-validation")
                cfg.fast_validation = true;
            else if (flag == "--profile-stages")
                cfg.profile_sample_interval = StageProfiler::kDefaultSampleInterval;
            else if (flag == "--live-pacing")
            {
                cfg.live_pacing = true;
                cfg.live_pacing_speed = 1.0;
            }
            else if (flag.compare(0, kLivePacingPrefix.size(), kLivePacingPrefix) == 0)
            {
                const std::string value = flag.substr(kLivePacingPrefix.size());
                try
                {
                    cfg.live_pacing_speed = std::stod(value);
                }
                catch (const std::exception&)
                {
                    error = "--live-pacing speed must be a number";
                    return false;
                }
                if (!(cfg.live_pacing_speed > 0.0))
                {
                    error = "--live-pacing speed must be positive";
                    return false;
                }
                cfg.live_pacing = true;
            }
            else if (flag.compare(0, kRecordPrefix.size(), kRecordPrefix) == 0)
            {
                // The recorder writes the two streams the L2 replay reads: a trade file and a depth
                // file. The L1 replay's second stream is a BBO quote, and no replay CSV in this
                // project holds one as rows, so asking to record there is refused rather than
                // silently ignored.
                if (!is_l2_family)
                {
                    error = "--record is an l2_replay or ws flag: the L1 replay's second stream is a "
                            "BBO quote, which the replay CSV formats cannot carry as rows";
                    return false;
                }
                if (flag.size() == kRecordPrefix.size())
                {
                    error = "--record needs a file prefix";
                    return false;
                }
                cfg.record_prefix = flag.substr(kRecordPrefix.size());
            }
            else if (flag == kFeedThreadFlag)
            {
                if (!is_l2_family)
                {
                    error = "--feed-thread is an l2_replay or ws flag: the L1 replay's second stream "
                            "is a BBO quote, and a quote is not what this hand-off carries";
                    return false;
                }
                cfg.feed_thread = true;
            }
            else if (flag.compare(0, kWebSocketTargetPrefix.size(), kWebSocketTargetPrefix) == 0)
            {
                if (cfg.mode != AppMode::WebSocket)
                {
                    error = "--ws-target is a ws flag: it is the HTTP path the live handshake asks for";
                    return false;
                }
                const std::string target = flag.substr(kWebSocketTargetPrefix.size());
                if (target.empty() || target.front() != '/')
                {
                    error = "--ws-target must be a path beginning with /";
                    return false;
                }
                cfg.ws_target = target;
            }
            else if (flag.compare(0, kWebSocketRingPrefix.size(), kWebSocketRingPrefix) == 0)
            {
                if (cfg.mode != AppMode::WebSocket)
                {
                    error = "--ws-ring-capacity is a ws flag: it sizes the live feed's input ring";
                    return false;
                }
                uint64_t capacity = 0;
                if (!parse_unsigned(flag.substr(kWebSocketRingPrefix.size()), capacity) || capacity == 0)
                {
                    error = "--ws-ring-capacity must be a positive integer";
                    return false;
                }
                cfg.ws_ring_capacity = static_cast<std::size_t>(capacity);
            }
            else if (flag.compare(0, kIdleWaitPrefix.size(), kIdleWaitPrefix) == 0)
            {
                if (cfg.mode != AppMode::WebSocket)
                {
                    error = "--idle-wait-us is a ws flag: it is how a live reader waits on an empty stream";
                    return false;
                }
                uint64_t wait = 0;
                if (!parse_unsigned(flag.substr(kIdleWaitPrefix.size()), wait) || wait == 0)
                {
                    error = "--idle-wait-us must be a positive integer";
                    return false;
                }
                cfg.idle_wait_us = static_cast<int64_t>(wait);
            }
            else if (flag.compare(0, kRingCapacityPrefix.size(), kRingCapacityPrefix) == 0)
            {
                if (!is_l2_family)
                {
                    error = "--ring-capacity is an l2_replay or ws flag, beside --feed-thread";
                    return false;
                }
                uint64_t capacity = 0;
                if (!parse_unsigned(flag.substr(kRingCapacityPrefix.size()), capacity) || capacity == 0)
                {
                    error = "--ring-capacity must be a positive integer";
                    return false;
                }
                cfg.ring_capacity = static_cast<std::size_t>(capacity);
            }
            else if (flag == kPaperBrokerFlag)
            {
                if (!is_l2_family)
                {
                    error = "--paper-broker is an l2_replay or ws flag: it wraps that mode's engine";
                    return false;
                }
                cfg.paper_broker = true;
            }
            else if (flag.compare(0, kBrokerRejectPrefix.size(), kBrokerRejectPrefix) == 0)
            {
                if (!parse_fault_count(flag, kBrokerRejectPrefix, "--broker-reject-every",
                                       cfg.broker_reject_every))
                    return false;
            }
            else if (flag.compare(0, kBrokerPartialPrefix.size(), kBrokerPartialPrefix) == 0)
            {
                if (!parse_fault_count(flag, kBrokerPartialPrefix, "--broker-partial-every",
                                       cfg.broker_partial_every))
                    return false;
            }
            else if (flag.compare(0, kBrokerDropPrefix.size(), kBrokerDropPrefix) == 0)
            {
                if (!parse_fault_count(flag, kBrokerDropPrefix, "--broker-drop-every",
                                       cfg.broker_drop_every))
                    return false;
            }
            else if (flag.compare(0, kBrokerOutageAfterPrefix.size(), kBrokerOutageAfterPrefix) == 0)
            {
                if (!parse_fault_count(flag, kBrokerOutageAfterPrefix, "--broker-outage-after",
                                       cfg.broker_outage_after))
                    return false;
            }
            else if (flag.compare(0, kBrokerOutageHoldsPrefix.size(), kBrokerOutageHoldsPrefix) == 0)
            {
                if (!parse_fault_count(flag, kBrokerOutageHoldsPrefix, "--broker-outage-holds",
                                       cfg.broker_outage_holds))
                    return false;
            }
            else if (flag == kOrderGatewayFlag)
            {
                if (!is_l2_family)
                {
                    error = "--order-gateway is an l2_replay or ws flag: it wraps that mode's venue";
                    return false;
                }
                cfg.order_gateway = true;
            }
            else if (flag.compare(0, kGatewayAckTimeoutPrefix.size(), kGatewayAckTimeoutPrefix) == 0)
            {
                if (!parse_unsigned(flag.substr(kGatewayAckTimeoutPrefix.size()),
                                    cfg.gateway_ack_timeout_us) ||
                    cfg.gateway_ack_timeout_us == 0)
                {
                    error = "--gateway-ack-timeout-us must be a positive integer";
                    return false;
                }
            }
            else if (flag == kGatewayRetryTimeoutFlag)
            {
                if (!is_l2_family)
                {
                    error = "--gateway-retry-timeouts is an l2_replay or ws flag, beside --order-gateway";
                    return false;
                }
                cfg.gateway_retry_on_timeout = true;
            }
            else if (flag.compare(0, kProfileStagesPrefix.size(), kProfileStagesPrefix) == 0)
            {
                if (!parse_unsigned(flag.substr(kProfileStagesPrefix.size()),
                                    cfg.profile_sample_interval) ||
                    cfg.profile_sample_interval == 0)
                {
                    error = "--profile-stages interval must be a positive integer";
                    return false;
                }
            }
            else if (flag.compare(0, kMaxPositionPrefix.size(), kMaxPositionPrefix) == 0)
            {
                uint64_t limit = 0;
                if (!parse_unsigned(flag.substr(kMaxPositionPrefix.size()), limit) || limit == 0)
                {
                    error = "--max-position must be a positive integer";
                    return false;
                }
                cfg.position_limit = static_cast<int64_t>(limit);
            }
            else if (flag.compare(0, kParticipationLimitPrefix.size(), kParticipationLimitPrefix) == 0)
            {
                double limit = 0.0;
                std::istringstream stream(flag.substr(kParticipationLimitPrefix.size()));
                if (!(stream >> limit) || !(limit > 0.0) || limit > 1.0)
                {
                    error = "--participation-limit must be greater than 0 and at most 1";
                    return false;
                }
                cfg.participation_limit = limit;
            }
            else if (flag.compare(0, kTimeInForcePrefix.size(), kTimeInForcePrefix) == 0)
            {
                if (!parse_time_in_force(flag.substr(kTimeInForcePrefix.size()), cfg.time_in_force))
                {
                    error = "--time-in-force must be gtc, ioc, or fok";
                    return false;
                }
                cfg.time_in_force_set = true;
            }
            else if (flag.compare(0, kSettleTakerPrefix.size(), kSettleTakerPrefix) == 0)
            {
                double bps = 0.0;
                std::istringstream stream(flag.substr(kSettleTakerPrefix.size()));
                if (!(stream >> bps) || bps < 0.0)
                {
                    error = "--settle-taker-bps must be a non-negative number of basis points";
                    return false;
                }
                cfg.settle_taker_bps = bps;
            }
            else if (flag.compare(0, kTrendParamsPrefix.size(), kTrendParamsPrefix) == 0)
            {
                const std::string text = flag.substr(kTrendParamsPrefix.size());
                std::vector<double> values;
                std::istringstream items(text);
                std::string piece;
                while (std::getline(items, piece, ','))
                {
                    std::istringstream item(piece);
                    double value = 0.0;
                    item >> value;
                    // A number extracted at the end of the piece already sets eofbit; asking std::ws for
                    // more would set failbit on that eof and reject every well-formed value.
                    if (!item.eof()) item >> std::ws;
                    if (item.fail() || !item.eof())
                    {
                        error = "--trend-params must be FAST,SLOW,ENTRY_TICKS,EXIT_TICKS,STOP_TICKS[,"
                                "COOLDOWN_VIEWS[,HOLDING_VIEWS]]";
                        return false;
                    }
                    values.push_back(value);
                }
                if (values.size() < 5 || values.size() > 7)
                {
                    error = "--trend-params must be FAST,SLOW,ENTRY_TICKS,EXIT_TICKS,STOP_TICKS[,"
                            "COOLDOWN_VIEWS[,HOLDING_VIEWS]]";
                    return false;
                }
                const auto positive_integer = [](double value, double maximum)
                {
                    return value >= 1.0 && value <= maximum &&
                           value == static_cast<double>(static_cast<uint64_t>(value));
                };
                const auto non_negative_integer = [](double value, double maximum)
                {
                    return value >= 0.0 && value <= maximum &&
                           value == static_cast<double>(static_cast<uint64_t>(value));
                };
                if (!positive_integer(values[0], 1000000.0) ||
                    !positive_integer(values[1], 1000000.0) || !(values[2] > 0.0) ||
                    values[3] < 0.0 || values[4] < 0.0 ||
                    (values.size() > 5 && !non_negative_integer(values[5], 1000000.0)) ||
                    (values.size() > 6 && !positive_integer(values[6], 1000000000.0)))
                {
                    error = "--trend-params needs positive view counts, a positive entry band, and "
                            "non-negative exit and stop bands";
                    return false;
                }
                cfg.trend.fast_views = static_cast<uint64_t>(values[0]);
                cfg.trend.slow_views = static_cast<uint64_t>(values[1]);
                cfg.trend.entry_ticks = values[2];
                cfg.trend.exit_ticks = values[3];
                cfg.trend.stop_ticks = values[4];
                if (values.size() > 5)
                    cfg.trend.exit_cooldown_views = static_cast<uint64_t>(values[5]);
                if (values.size() > 6)
                    cfg.trend.max_holding_views = static_cast<uint64_t>(values[6]);
                cfg.trend.set = true;
            }
            else if (flag.compare(0, kTrendEntryPrefix.size(), kTrendEntryPrefix) == 0)
            {
                // `side=own` is the point of the flag; the other keys are optional, so naming the flag without them
                // asks for the passive entry with the strategy's own improve distance and no age limit.
                const std::string text = flag.substr(kTrendEntryPrefix.size());
                std::istringstream fields(text);
                std::string field;
                while (std::getline(fields, field, ','))
                {
                    const std::size_t equals = field.find('=');
                    if (equals == std::string::npos)
                    {
                        error = "--trend-entry is side=touch|own,ticks=N,max_age=VIEWS,cooldown=VIEWS";
                        return false;
                    }
                    const std::string key = field.substr(0, equals);
                    const std::string value = field.substr(equals + 1);
                    if (key == "side")
                    {
                        if (value != "own" && value != "touch")
                        {
                            error = "--trend-entry side is touch or own";
                            return false;
                        }
                        cfg.trend_entry.own_side = value == "own";
                        continue;
                    }
                    if (key != "ticks" && key != "max_age" && key != "cooldown")
                    {
                        error = "--trend-entry does not know '" + key + "'";
                        return false;
                    }
                    const bool views = key != "ticks";
                    std::istringstream item(value);
                    double parsed = 0.0;
                    item >> parsed;
                    // A number extracted at the end of the piece already sets eofbit; asking std::ws for more would
                    // set failbit on that eof and reject every well-formed value.
                    if (!item.eof()) item >> std::ws;
                    const bool whole = parsed == static_cast<double>(static_cast<uint64_t>(parsed));
                    const bool valid = !item.fail() && item.eof() && parsed >= 0.0 && parsed <= 1000000.0 &&
                                       (!views || whole) && (views || parsed > 0.0);
                    if (!valid)
                    {
                        error = "--trend-entry " + key + " must be a " +
                                (views ? "non-negative whole number of views" : "positive number of ticks");
                        return false;
                    }
                    if (key == "ticks") cfg.trend_entry.improve_ticks = parsed;
                    else if (key == "max_age") cfg.trend_entry.max_age_views = static_cast<uint64_t>(parsed);
                    else cfg.trend_entry.cooldown_views = static_cast<uint64_t>(parsed);
                }
            }
            else if (flag.compare(0, kThrottleAdversePrefix.size(), kThrottleAdversePrefix) == 0)
            {
                std::istringstream stream(flag.substr(kThrottleAdversePrefix.size()));
                double bps = 0.0;
                if (!(stream >> bps) || bps < 0.0)
                {
                    error = "--throttle-adverse-bps must not be negative";
                    return false;
                }
                cfg.throttle_adverse_bps = bps;
            }
            else if (flag.compare(0, kThrottleUnitsPrefix.size(), kThrottleUnitsPrefix) == 0)
            {
                std::istringstream stream(flag.substr(kThrottleUnitsPrefix.size()));
                uint64_t units = 0;
                if (!(stream >> units))
                {
                    error = "--throttle-units is a quantity in engine units; zero pauses the adding side";
                    return false;
                }
                cfg.throttle_units = units;
            }
            else if (flag.compare(0, kPauseFloorBpsPrefix.size(), kPauseFloorBpsPrefix) == 0)
            {
                // Replay-only floor under the tick speed ruler (task-40); not a live key.
                std::istringstream stream(flag.substr(kPauseFloorBpsPrefix.size()));
                double bps = 0.0;
                if (!(stream >> bps) || !(bps >= 0.0) || !std::isfinite(bps))
                {
                    error = "--pause-floor-bps must not be negative";
                    return false;
                }
                cfg.pause_floor_bps = bps;
            }
            else if (flag.compare(0, kRefreshFloorBpsPrefix.size(), kRefreshFloorBpsPrefix) == 0)
            {
                // Replay-only floor under the tick refresh ruler (task-40); not a live key.
                std::istringstream stream(flag.substr(kRefreshFloorBpsPrefix.size()));
                double bps = 0.0;
                if (!(stream >> bps) || !(bps >= 0.0) || !std::isfinite(bps))
                {
                    error = "--refresh-floor-bps must not be negative";
                    return false;
                }
                cfg.refresh_floor_bps = bps;
            }
            else if (flag == kAmendInsteadOfCancelFlag)
                cfg.amend_instead_of_cancel = true;
            else if (flag.compare(0, kDepthLevelsPrefix.size(), kDepthLevelsPrefix) == 0)
            {
                uint64_t levels = 0;
                std::istringstream stream(flag.substr(kDepthLevelsPrefix.size()));
                if (!(stream >> levels) || levels < 1 || levels > 50)
                {
                    error = "--depth-levels is a book-level count in [1, 50]";
                    return false;
                }
                cfg.depth_levels = levels;
            }
            else if (flag.compare(0, kInventoryTierFracPrefix.size(), kInventoryTierFracPrefix) == 0)
            {
                double frac = 0.0;
                std::istringstream stream(flag.substr(kInventoryTierFracPrefix.size()));
                if (!(stream >> frac) || frac < 0.0 || frac > 1.0)
                {
                    error = "--inventory-tier-frac is the |position|/cap threshold in [0, 1] (0 leaves the tier off)";
                    return false;
                }
                cfg.inventory_tier_frac = frac;
            }
            else if (flag.compare(0, kInventoryTierBpsPrefix.size(), kInventoryTierBpsPrefix) == 0)
            {
                double bps = 0.0;
                std::istringstream stream(flag.substr(kInventoryTierBpsPrefix.size()));
                if (!(stream >> bps) || bps < 0.0 || bps > 1000.0)
                {
                    error = "--inventory-tier-bps is the tier's center step in basis points of the fair price";
                    return false;
                }
                cfg.inventory_tier_bps = bps;
            }
            else if (flag.compare(0, kWallGateMsPrefix.size(), kWallGateMsPrefix) == 0)
            {
                uint64_t ms = 0;
                std::istringstream stream(flag.substr(kWallGateMsPrefix.size()));
                if (!(stream >> ms) || ms > 600000ULL)
                {
                    error = "--wall-gate-ms is a level age in milliseconds (0 turns the gate off)";
                    return false;
                }
                cfg.wall_gate_ms = ms;
            }
            else if (flag.compare(0, kWallGateBinaryPrefix.size(), kWallGateBinaryPrefix) == 0)
            {
                const std::string mode = std::string(flag.substr(kWallGateBinaryPrefix.size()));
                if (mode != "on" && mode != "off")
                {
                    error = "--wall-gate-binary is on or off";
                    return false;
                }
                cfg.wall_gate_binary = mode == "on";
            }
            else if (flag.compare(0, kWallGateNormPrefix.size(), kWallGateNormPrefix) == 0)
            {
                const std::string mode = std::string(flag.substr(kWallGateNormPrefix.size()));
                if (mode != "raw" && mode != "credible")
                {
                    error = "--wall-gate-norm is raw or credible";
                    return false;
                }
                cfg.wall_gate_norm_raw = mode == "raw";
            }
            else if (flag.compare(0, kSingleSidedEnterPrefix.size(), kSingleSidedEnterPrefix) == 0)
            {
                double enter = 0.0;
                std::istringstream stream(flag.substr(kSingleSidedEnterPrefix.size()));
                if (!(stream >> enter) || enter <= 0.0 || enter > 1.0)
                {
                    error = "--single-sided-enter is a trade-imbalance threshold in (0, 1]";
                    return false;
                }
                cfg.single_sided_enter = enter;
            }
            else if (flag.compare(0, kSingleSidedExitPrefix.size(), kSingleSidedExitPrefix) == 0)
            {
                double exit = 0.0;
                std::istringstream stream(flag.substr(kSingleSidedExitPrefix.size()));
                if (!(stream >> exit) || exit < 0.0 || exit > 1.0)
                {
                    error = "--single-sided-exit is a trade-imbalance threshold in [0, 1]";
                    return false;
                }
                cfg.single_sided_exit = exit;
            }
            else if (flag.compare(0, kHawkesTauPrefix.size(), kHawkesTauPrefix) == 0)
            {
                double tau = 0.0;
                std::istringstream stream(flag.substr(kHawkesTauPrefix.size()));
                if (!(stream >> tau) || tau < 100.0 || tau > 60000.0)
                {
                    error = "--hawkes-tau-ms is the taker intensity's decay in ms, 100 to 60000";
                    return false;
                }
                cfg.hawkes_tau_ms = tau;
            }
            else if (flag.compare(0, kHawkesRatioPrefix.size(), kHawkesRatioPrefix) == 0)
            {
                double ratio = 0.0;
                std::istringstream stream(flag.substr(kHawkesRatioPrefix.size()));
                if (!(stream >> ratio) || ratio <= 0.0 || ratio > 1.0)
                {
                    error = "--hawkes-ratio is a flow-share threshold in (0, 1]";
                    return false;
                }
                cfg.hawkes_ratio = ratio;
            }
            else if (flag.compare(0, kHawkesMovePrefix.size(), kHawkesMovePrefix) == 0)
            {
                double move = 0.0;
                std::istringstream stream(flag.substr(kHawkesMovePrefix.size()));
                if (!(stream >> move) || move < 0.0 || move > 1000.0)
                {
                    error = "--hawkes-move-bps is the conditional pull's 1 s move in bps, 0 to 1000";
                    return false;
                }
                cfg.hawkes_move_bps = move;
            }
            else if (flag.compare(0, kHawkesHoldPrefix.size(), kHawkesHoldPrefix) == 0)
            {
                uint64_t hold = 0;
                std::istringstream stream(flag.substr(kHawkesHoldPrefix.size()));
                if (!(stream >> hold) || hold > 60000ULL)
                {
                    error = "--hawkes-hold-ms is the pulled side's hold in ms, 0 to 60000";
                    return false;
                }
                cfg.hawkes_hold_ms = hold;
            }
            else if (flag.compare(0, kVolumeSkewPrefix.size(), kVolumeSkewPrefix) == 0)
            {
                // `<percent>:<scale>` bands, comma separated: percent is |position|/inventory_limit, scale the
                // multiplier on the adding side's new quote quantity.
                const std::string spec = std::string(flag.substr(kVolumeSkewPrefix.size()));
                std::vector<std::pair<double, double>> bands;
                std::size_t start = 0;
                while (start <= spec.size())
                {
                    const std::size_t comma = spec.find(',', start);
                    const std::string item = spec.substr(
                        start, comma == std::string::npos ? std::string::npos : comma - start);
                    const std::size_t colon = item.find(':');
                    double percent = 0.0;
                    double scale = 0.0;
                    std::istringstream percent_stream(item.substr(0, colon));
                    std::istringstream scale_stream(colon == std::string::npos ? std::string{}
                                                                                : item.substr(colon + 1));
                    if (colon == std::string::npos || !(percent_stream >> percent) ||
                        !(scale_stream >> scale) || percent <= 0.0 || percent > 100.0 || scale <= 0.0 ||
                        scale > 1.0)
                    {
                        error = "--volume-skew is <percent>:<scale> bands, comma separated, percent in (0, 100] "
                                "and scale in (0, 1]";
                        return false;
                    }
                    bands.emplace_back(percent / 100.0, scale);
                    if (comma == std::string::npos) break;
                    start = comma + 1;
                }
                std::sort(bands.begin(), bands.end(),
                          [](const std::pair<double, double>& a, const std::pair<double, double>& b)
                          { return a.first < b.first; });
                cfg.volume_skew = std::move(bands);
            }
            else if (flag.compare(0, kMlToxicityQuantilePrefix.size(), kMlToxicityQuantilePrefix) == 0)
            {
                int quantile = 0;
                std::istringstream stream(std::string(flag.substr(kMlToxicityQuantilePrefix.size())));
                if (!(stream >> quantile) || (quantile != 0 && quantile != 1 && quantile != 2 && quantile != 5))
                {
                    error = "--ml-toxicity-quantile is 0 (off), 1, 2 or 5 -- the cal top 1%/2%/5% frozen threshold";
                    return false;
                }
                cfg.ml_toxicity_quantile = quantile;
            }
            else if (flag.compare(0, kMlToxicityTicksPrefix.size(), kMlToxicityTicksPrefix) == 0)
            {
                double ticks = 0.0;
                std::istringstream stream(std::string(flag.substr(kMlToxicityTicksPrefix.size())));
                if (!(stream >> ticks) || ticks <= 0.0 || ticks > 100.0)
                {
                    error = "--ml-toxicity-ticks is the ML gate's retreat distance in ticks, in (0, 100]";
                    return false;
                }
                cfg.ml_toxicity_ticks = ticks;
            }
            else if (flag.compare(0, kMlToxicityTtlPrefix.size(), kMlToxicityTtlPrefix) == 0)
            {
                double ttl = 0.0;
                std::istringstream stream(std::string(flag.substr(kMlToxicityTtlPrefix.size())));
                if (!(stream >> ttl) || ttl <= 0.0 || ttl > 600000.0)
                {
                    error = "--ml-toxicity-ttl-ms is the ML gate's retreat time-to-live in ms, in (0, 600000]";
                    return false;
                }
                cfg.ml_toxicity_ttl_ms = ttl;
            }
            else if (flag.compare(0, kMlToxicityInventoryPrefix.size(), kMlToxicityInventoryPrefix) == 0)
            {
                double frac = 0.0;
                std::istringstream stream(std::string(flag.substr(kMlToxicityInventoryPrefix.size())));
                if (!(stream >> frac) || frac < 0.0 || frac > 1.0)
                {
                    error = "--ml-toxicity-inventory-frac is |position|/cap in [0, 1] (0 disables the asymmetry)";
                    return false;
                }
                cfg.ml_toxicity_inventory_frac = frac;
            }
            else if (flag.compare(0, kMlFeatureDumpPrefix.size(), kMlFeatureDumpPrefix) == 0)
            {
                const std::string prefix = std::string(flag.substr(kMlFeatureDumpPrefix.size()));
                if (prefix.empty())
                {
                    error = "--dump-ml-features is a non-empty CSV prefix";
                    return false;
                }
                cfg.ml_feature_dump = prefix;
            }
            else if (flag.compare(0, kMlFeatureDumpEveryPrefix.size(), kMlFeatureDumpEveryPrefix) == 0)
            {
                int every = 0;
                std::istringstream stream(std::string(flag.substr(kMlFeatureDumpEveryPrefix.size())));
                if (!(stream >> every) || every < 1 || every > 1000)
                {
                    error = "--dump-ml-every is the per-view dump stride, 1 to 1000";
                    return false;
                }
                cfg.ml_feature_dump_every = every;
            }
            else if (flag.compare(0, kMlFlatModelPrefix.size(), kMlFlatModelPrefix) == 0)
            {
                const std::string path = std::string(flag.substr(kMlFlatModelPrefix.size()));
                if (path.empty())
                {
                    error = "--ml-toxicity-flat-model is a non-empty bundle path";
                    return false;
                }
                cfg.ml_flat_model_path = path;
            }
            else if (flag.compare(0, kMlToxicityBandPrefix.size(), kMlToxicityBandPrefix) == 0)
            {
                const std::string spec = std::string(flag.substr(kMlToxicityBandPrefix.size()));
                const std::size_t colon = spec.find(':');
                double lo = 0.0;
                double hi = 0.0;
                std::istringstream lo_stream(spec.substr(0, colon));
                std::istringstream hi_stream(colon == std::string::npos ? std::string{} : spec.substr(colon + 1));
                if (colon == std::string::npos || !(lo_stream >> lo) || !(hi_stream >> hi) ||
                    lo <= 0.0 || hi <= lo || hi > 100.0)
                {
                    error = "--ml-toxicity-band is <lo>:<hi> depth-drop percents, 0 < lo < hi <= 100";
                    return false;
                }
                cfg.ml_toxicity_band_lo_pct = lo;
                cfg.ml_toxicity_band_hi_pct = hi;
            }
            else if (flag.compare(0, kMlToxicityExtremeTakerPrefix.size(), kMlToxicityExtremeTakerPrefix) == 0)
            {
                double taker = 0.0;
                std::istringstream stream(std::string(flag.substr(kMlToxicityExtremeTakerPrefix.size())));
                if (!(stream >> taker) || taker < 0.0 || taker > 1.0)
                {
                    error = "--ml-toxicity-extreme-taker is the |taker share| the S3 quiet-time path requires, in [0, 1]";
                    return false;
                }
                cfg.ml_toxicity_extreme_taker = taker;
            }
            else if (flag.compare(0, kMlToxicityModelPrefix.size(), kMlToxicityModelPrefix) == 0)
            {
                int model = 0;
                std::istringstream stream(std::string(flag.substr(kMlToxicityModelPrefix.size())));
                if (!(stream >> model) || (model != 1 && model != 2))
                {
                    error = "--ml-toxicity-model is 1 (the M2 GBDT-B) or 2 (the S2 weighted refit)";
                    return false;
                }
                cfg.ml_toxicity_model = model;
            }
            else if (flag == "--state-routed-exit")
            {
                cfg.state_routed_exit = true;
            }
            else if (flag == "--state-routed-no-taker")
            {
                cfg.state_routed_no_taker = true;
            }
            else if (flag.compare(0, kLayerGatePosFracPrefix.size(), kLayerGatePosFracPrefix) == 0)
            {
                std::istringstream stream(flag.substr(kLayerGatePosFracPrefix.size()));
                double frac = 0.0;
                if (!(stream >> frac) || !(frac > 0.0) || frac > 1.0)
                {
                    error = "--layer-gate-pos-frac is a fraction in (0, 1]: the adding side's extra layers stop at that share of the cap";
                    return false;
                }
                cfg.layer_gate_pos_frac = frac;
            }
            else if (flag.compare(0, kAgingAddStopMinAdversePrefix.size(), kAgingAddStopMinAdversePrefix) == 0)
            {
                std::istringstream stream(flag.substr(kAgingAddStopMinAdversePrefix.size()));
                double bps = 0.0;
                if (!(stream >> bps) || !(bps >= 0.0) || !std::isfinite(bps))
                {
                    error = "--aging-add-stop-min-adverse-bps must be a non-negative number of bps (0 = the old age-alone stop)";
                    return false;
                }
                cfg.aging_add_stop_min_adverse_bps = bps;
            }
            else if (flag.compare(0, kAgingAddStopDiffusionKPrefix.size(), kAgingAddStopDiffusionKPrefix) == 0)
            {
                std::istringstream stream(flag.substr(kAgingAddStopDiffusionKPrefix.size()));
                double kappa = 0.0;
                if (!(stream >> kappa) || !(kappa >= 0.0) || !std::isfinite(kappa))
                {
                    error = "--aging-add-stop-diffusion-k must be a non-negative multiplier (0 = off)";
                    return false;
                }
                cfg.aging_add_stop_diffusion_k = kappa;
            }
            else if (flag.compare(0, kAgingAddStopMinSPrefix.size(), kAgingAddStopMinSPrefix) == 0)
            {
                std::istringstream stream(flag.substr(kAgingAddStopMinSPrefix.size()));
                double seconds = 0.0;
                if (!(stream >> seconds) || !(seconds > 0.0) || !std::isfinite(seconds))
                {
                    error = "--aging-add-stop-min-s must be a positive number of seconds (default 60)";
                    return false;
                }
                cfg.aging_add_stop_min_s = seconds;
            }
                                                                                                                                                            else if (flag.compare(0, kAgingWalkPrefix.size(), kAgingWalkPrefix) == 0)
            {
                std::istringstream stream(flag.substr(kAgingWalkPrefix.size()));
                double seconds = 0.0;
                if (!(stream >> seconds) || !(seconds > 0.0))
                {
                    error = "--aging-walk-s must be a positive number of seconds";
                    return false;
                }
                cfg.aging_walk_s = seconds;
            }
            else if (flag.compare(0, kAgingTakerPrefix.size(), kAgingTakerPrefix) == 0)
            {
                std::istringstream stream(flag.substr(kAgingTakerPrefix.size()));
                double seconds = 0.0;
                if (!(stream >> seconds) || !(seconds > 0.0))
                {
                    error = "--aging-taker-s must be a positive number of seconds";
                    return false;
                }
                cfg.aging_taker_s = seconds;
            }
            else if (flag.compare(0, kAgingTakerSlicePrefix.size(), kAgingTakerSlicePrefix) == 0)
            {
                std::istringstream stream(flag.substr(kAgingTakerSlicePrefix.size()));
                uint64_t contracts = 0;
                if (!(stream >> contracts))
                {
                    error = "--aging-taker-slice-ct is a contract count (0 = the whole room per slice)";
                    return false;
                }
                cfg.aging_taker_slice_ct = contracts;
            }
            else if (flag.compare(0, kTakerFeeBpsPrefix.size(), kTakerFeeBpsPrefix) == 0)
            {
                std::istringstream stream(flag.substr(kTakerFeeBpsPrefix.size()));
                double bps = 0.0;
                if (!(stream >> bps) || bps < 0.0)
                {
                    error = "--taker-fee-bps must be zero or a non-negative fee in basis points";
                    return false;
                }
                cfg.taker_fee_rate = bps / 1e4;
                cfg.has_taker_fee_rate = true;
            }
                                    else if (flag.compare(0, kStateTakerUSafePrefix.size(), kStateTakerUSafePrefix) == 0)
            {
                std::istringstream stream(flag.substr(kStateTakerUSafePrefix.size()));
                double frac = 0.0;
                if (!(stream >> frac) || !(frac > 0.0) || frac > 1.0)
                {
                    error = "--state-taker-u-safe is a fraction in (0, 1] of the inventory cap: the |position|/L0 entry threshold";
                    return false;
                }
                cfg.state_taker_u_safe = frac;
            }
            else if (flag.compare(0, kStateTakerTPrefix.size(), kStateTakerTPrefix) == 0)
            {
                std::istringstream stream(flag.substr(kStateTakerTPrefix.size()));
                double seconds = 0.0;
                if (!(stream >> seconds) || !(seconds > 0.0))
                {
                    error = "--state-taker-t must be a positive number of seconds";
                    return false;
                }
                cfg.state_taker_t = seconds;
            }
            else if (flag.compare(0, kStateTakerSliceFracPrefix.size(), kStateTakerSliceFracPrefix) == 0)
            {
                std::istringstream stream(flag.substr(kStateTakerSliceFracPrefix.size()));
                double frac = 0.0;
                if (!(stream >> frac) || !(frac > 0.0) || frac > 1.0)
                {
                    error = "--state-taker-slice-frac is a fraction in (0, 1] of L0 per taker slice";
                    return false;
                }
                cfg.state_taker_slice_frac = frac;
            }
            else if (flag.compare(0, kStateTakerWalkTicksPrefix.size(), kStateTakerWalkTicksPrefix) == 0)
            {
                std::istringstream stream(flag.substr(kStateTakerWalkTicksPrefix.size()));
                double ticks = 0.0;
                if (!(stream >> ticks) || !(ticks > 0.0))
                {
                    error = "--state-taker-walk-ticks must be a positive number of ticks (the IOC limit bound beyond touch)";
                    return false;
                }
                cfg.state_taker_walk_ticks = ticks;
            }
            else if (flag.compare(0, kStateTakerPassiveTicksPrefix.size(), kStateTakerPassiveTicksPrefix) == 0)
            {
                std::istringstream stream(flag.substr(kStateTakerPassiveTicksPrefix.size()));
                double ticks = 0.0;
                if (!(stream >> ticks) || !(ticks > 0.0))
                {
                    error = "--state-taker-passive-ticks must be a positive number of ticks (the closing-side walk while latched)";
                    return false;
                }
                cfg.state_taker_passive_ticks = ticks;
            }
            else if (flag.compare(0, kStateTakerRvMultPrefix.size(), kStateTakerRvMultPrefix) == 0)
            {
                std::istringstream stream(flag.substr(kStateTakerRvMultPrefix.size()));
                double mult = 0.0;
                if (!(stream >> mult) || !(mult > 0.0))
                {
                    error = "--state-taker-rv-mult must be a positive multiple of the 27.5 bps/sqrt(min) sigma_ref";
                    return false;
                }
                cfg.state_taker_rv_mult = mult;
            }
            else if (flag.compare(0, kStateTakerMoveTicksPrefix.size(), kStateTakerMoveTicksPrefix) == 0)
            {
                std::istringstream stream(flag.substr(kStateTakerMoveTicksPrefix.size()));
                double ticks = 0.0;
                if (!(stream >> ticks) || !(ticks > 0.0))
                {
                    error = "--state-taker-move-ticks must be a positive number of ticks";
                    return false;
                }
                cfg.state_taker_move_ticks = ticks;
            }
            else if (flag.compare(0, kStateTakerMoveWindowPrefix.size(), kStateTakerMoveWindowPrefix) == 0)
            {
                std::istringstream stream(flag.substr(kStateTakerMoveWindowPrefix.size()));
                double seconds = 0.0;
                if (!(stream >> seconds) || !(seconds > 0.0))
                {
                    error = "--state-taker-move-window-s must be a positive number of seconds";
                    return false;
                }
                cfg.state_taker_move_window_s = seconds;
            }
            else if (flag.compare(0, kLayerFracPrefix.size(), kLayerFracPrefix) == 0)
            {
                std::istringstream stream(flag.substr(kLayerFracPrefix.size()));
                double frac = 0.0;
                if (!(stream >> frac) || !(frac > 0.0) || frac >= 1.0)
                {
                    error = "--layer-frac is a fraction in (0, 1): the L1 share of Base's per-side total (0.50 = Base)";
                    return false;
                }
                cfg.layer_frac = frac;
            }
            else if (flag.compare(0, kCloseGiveCtOnPrefix.size(), kCloseGiveCtOnPrefix) == 0)
            {
                uint64_t contracts = 0;
                if (!parse_unsigned(std::string(flag.substr(kCloseGiveCtOnPrefix.size())), contracts) ||
                    contracts > 1'000'000'000ULL)
                {
                    error = "--close-give-ct-on is a contract count in [0, 1e9] (0 = off; 1 ct = units_per_contract units)";
                    return false;
                }
                cfg.close_give_ct_on = contracts;
            }
            else if (flag.compare(0, kCloseGiveCtOffPrefix.size(), kCloseGiveCtOffPrefix) == 0)
            {
                uint64_t contracts = 0;
                if (!parse_unsigned(std::string(flag.substr(kCloseGiveCtOffPrefix.size())), contracts) ||
                    contracts > 1'000'000'000ULL)
                {
                    error = "--close-give-ct-off is a contract count in [0, 1e9] (0 = no hysteresis, releases below on)";
                    return false;
                }
                cfg.close_give_ct_off = contracts;
            }
            else if (flag.compare(0, kCloseGiveTicksPrefix.size(), kCloseGiveTicksPrefix) == 0)
            {
                const std::string value = flag.substr(kCloseGiveTicksPrefix.size());
                double ticks = 0.0;
                std::istringstream stream(value);
                bool parsed = static_cast<bool>(stream >> ticks);
                if (parsed)
                {
                    stream >> std::ws;
                    parsed = stream.eof();
                }
                if (!parsed || !std::isfinite(ticks) || ticks < 0.0)
                {
                    error = "--close-give-ticks is a non-negative number of ticks (0 = join the closing-side touch)";
                    return false;
                }
                cfg.close_give_ticks = ticks;
            }
            else if (flag.compare(0, kCancelAddsCtOnPrefix.size(), kCancelAddsCtOnPrefix) == 0)
            {
                uint64_t contracts = 0;
                if (!parse_unsigned(std::string(flag.substr(kCancelAddsCtOnPrefix.size())), contracts) ||
                    contracts > 1'000'000'000ULL)
                {
                    error = "--cancel-adds-ct-on is a contract count in [0, 1e9] (0 = off; 1 ct = units_per_contract units)";
                    return false;
                }
                cfg.cancel_adds_ct_on = contracts;
            }
            else if (flag.compare(0, kCancelAddsCtOffPrefix.size(), kCancelAddsCtOffPrefix) == 0)
            {
                uint64_t contracts = 0;
                if (!parse_unsigned(std::string(flag.substr(kCancelAddsCtOffPrefix.size())), contracts) ||
                    contracts > 1'000'000'000ULL)
                {
                    error = "--cancel-adds-ct-off is a contract count in [0, 1e9] (0 = no hysteresis, resumes below on)";
                    return false;
                }
                cfg.cancel_adds_ct_off = contracts;
            }
            else if (flag.compare(0, kDynBudgetActivatePrefix.size(), kDynBudgetActivatePrefix) == 0)
            {
                const std::string value = flag.substr(kDynBudgetActivatePrefix.size());
                if (value != "always" && value != "inventory")
                {
                    error = "--dyn-budget-activate is always or inventory";
                    return false;
                }
                cfg.dyn_budget_activate = value;
            }
            else if (flag.compare(0, kDynBudgetActivateInvFracPrefix.size(), kDynBudgetActivateInvFracPrefix) == 0)
            {
                double frac = 0.0;
                std::istringstream stream(std::string(flag.substr(kDynBudgetActivateInvFracPrefix.size())));
                if (!(stream >> frac) || !(frac >= 0.0) || !(frac <= 1.0))
                {
                    error = "--dyn-budget-activate-inv-frac is a share of the inventory cap, zero to one";
                    return false;
                }
                cfg.dyn_budget_activate_inv_frac = frac;
            }
            else if (flag == "--dyn-budget-keep-skew-at-l0" || flag == "--dyn-budget-keep-skew-at-L0")
            {
                // The canonical spelling is lowercase; the capitalised `-L0` is accepted as an alias so the spelling
                // the owner/prediction wrote in the Line-C brief does not fail on the replay allowlist.
                cfg.dyn_budget_keep_skew_at_l0 = true;
            }
            else if (flag.compare(0, kSkewCurvePrefix.size(), kSkewCurvePrefix) == 0)
            {
                const std::string value = flag.substr(kSkewCurvePrefix.size());
                if (value != "linear" && value != "convex" && value != "stepped")
                {
                    error = "--skew-curve is linear, convex or stepped";
                    return false;
                }
                cfg.skew_curve = value;
            }
            else if (flag == "--linear-skew-off" ||
                     flag.compare(0, kLinearSkewOffPrefix.size(), kLinearSkewOffPrefix) == 0)
            {
                // Replay-only glue: a bare switch (also accepts =1 / =0 for arms files); any other suffix is refused
                // by name rather than read as truthy.
                if (flag == "--linear-skew-off")
                {
                    cfg.linear_skew_off = true;
                }
                else if (flag.size() > kLinearSkewOffPrefix.size() && flag[kLinearSkewOffPrefix.size()] == '=')
                {
                    const std::string value = flag.substr(kLinearSkewOffPrefix.size() + 1);
                    if (value == "1")
                        cfg.linear_skew_off = true;
                    else if (value == "0")
                        cfg.linear_skew_off = false;
                    else
                    {
                        error = "--linear-skew-off is a switch: name it bare, or --linear-skew-off=1 / =0";
                        return false;
                    }
                }
                else
                {
                    error = "--linear-skew-off is a switch: name it bare, or --linear-skew-off=1 / =0";
                    return false;
                }
            }
            else if (flag.compare(0, kSkewPowerPrefix.size(), kSkewPowerPrefix) == 0)
            {
                double power = 0.0;
                std::istringstream stream(std::string(flag.substr(kSkewPowerPrefix.size())));
                if (!(stream >> power) || !(power >= 1.0))
                {
                    error = "--skew-power is the convex exponent, at least 1 (1 = linear)";
                    return false;
                }
                cfg.skew_power = power;
            }
            else if (flag.compare(0, kSkewKneeFracPrefix.size(), kSkewKneeFracPrefix) == 0)
            {
                double knee = 0.0;
                std::istringstream stream(std::string(flag.substr(kSkewKneeFracPrefix.size())));
                if (!(stream >> knee) || !(knee >= 0.0) || !(knee < 1.0))
                {
                    error = "--skew-knee-frac is the stepped deadband, zero to below one";
                    return false;
                }
                cfg.skew_knee_frac = knee;
            }
            else if (flag == "--ml-toxicity-per-view")
            {
                cfg.ml_toxicity_per_view = true;
            }
            else if (flag.compare(0, kObiAdverseThresholdPrefix.size(), kObiAdverseThresholdPrefix) == 0)
            {
                double threshold = 0.0;
                std::istringstream stream(flag.substr(kObiAdverseThresholdPrefix.size()));
                if (!(stream >> threshold) || threshold <= 0.0 || threshold > 1.0)
                {
                    error = "--obi-adverse-threshold is a touch imbalance magnitude in (0, 1]";
                    return false;
                }
                cfg.obi_adverse_threshold = threshold;
            }
            else if (flag.compare(0, kObiAdverseTicksPrefix.size(), kObiAdverseTicksPrefix) == 0)
            {
                double ticks = 0.0;
                std::istringstream stream(flag.substr(kObiAdverseTicksPrefix.size()));
                if (!(stream >> ticks) || ticks < 0.0 || ticks > 10.0)
                {
                    error = "--obi-adverse-ticks is the thin side's widening in ticks, 0 to 10";
                    return false;
                }
                cfg.obi_adverse_ticks = ticks;
            }
            else if (flag.compare(0, kObiCancelThresholdPrefix.size(), kObiCancelThresholdPrefix) == 0)
            {
                const std::string value = flag.substr(kObiCancelThresholdPrefix.size());
                double threshold = 0.0;
                std::istringstream stream(value);
                bool parsed = static_cast<bool>(stream >> threshold);
                if (parsed)
                {
                    stream >> std::ws;
                    parsed = stream.eof();
                }
                if (!parsed || !std::isfinite(threshold) || threshold < 0.0 || threshold > 1.0)
                {
                    error = "--obi-cancel-threshold is a touch imbalance magnitude in [0, 1] (0 = off)";
                    return false;
                }
                cfg.obi_cancel_threshold = threshold;
            }
            // V2 Module 2 generic DAS (replay-only, default off): coin-agnostic depth + natural-turnover sizing.
            else if (flag.compare(0, kV2DasLevelsPrefix.size(), kV2DasLevelsPrefix) == 0)
            {
                uint64_t v = 0;
                std::istringstream stream(std::string(flag.substr(kV2DasLevelsPrefix.size())));
                if (!(stream >> v) || v < 1 || v > 10)
                {
                    error = "--v2-das-levels is a depth level count in [1, 10]";
                    return false;
                }
                cfg.v2_das_levels = v;
            }
            else if (flag.compare(0, kV2DasTargetFracPrefix.size(), kV2DasTargetFracPrefix) == 0)
            {
                double v = 0.0;
                std::istringstream stream(std::string(flag.substr(kV2DasTargetFracPrefix.size())));
                if (!(stream >> v) || !std::isfinite(v) || v <= 0.0 || v > 1.0)
                {
                    error = "--v2-das-target-frac is a fraction of own-side depth USD in (0, 1]";
                    return false;
                }
                cfg.v2_das_target_frac = v;
            }
            else if (flag.compare(0, kV2DasTargetFloorPrefix.size(), kV2DasTargetFloorPrefix) == 0)
            {
                double v = 0.0;
                std::istringstream stream(std::string(flag.substr(kV2DasTargetFloorPrefix.size())));
                if (!(stream >> v) || !std::isfinite(v) || v <= 0.0 || v > 1000.0)
                {
                    error = "--v2-das-target-floor-usd is USD in (0, 1000]";
                    return false;
                }
                cfg.v2_das_target_floor_usd = v;
            }
            else if (flag.compare(0, kV2DasTargetCapPrefix.size(), kV2DasTargetCapPrefix) == 0)
            {
                double v = 0.0;
                std::istringstream stream(std::string(flag.substr(kV2DasTargetCapPrefix.size())));
                if (!(stream >> v) || !std::isfinite(v) || v <= 0.0 || v > 1000.0)
                {
                    error = "--v2-das-target-cap-usd is USD in (0, 1000]";
                    return false;
                }
                cfg.v2_das_target_cap_usd = v;
            }
            else if (flag.compare(0, kV2DasLmaxFracPrefix.size(), kV2DasLmaxFracPrefix) == 0)
            {
                double v = 0.0;
                std::istringstream stream(std::string(flag.substr(kV2DasLmaxFracPrefix.size())));
                if (!(stream >> v) || !std::isfinite(v) || v <= 0.0 || v > 1.0)
                {
                    error = "--v2-das-lmax-frac is a fraction of the thinner-side depth USD in (0, 1]";
                    return false;
                }
                cfg.v2_das_lmax_frac = v;
            }
            else if (flag.compare(0, kV2DasLmaxFloorPrefix.size(), kV2DasLmaxFloorPrefix) == 0)
            {
                double v = 0.0;
                std::istringstream stream(std::string(flag.substr(kV2DasLmaxFloorPrefix.size())));
                if (!(stream >> v) || !std::isfinite(v) || v <= 0.0 || v > 1000.0)
                {
                    error = "--v2-das-lmax-floor-usd is USD in (0, 1000]";
                    return false;
                }
                cfg.v2_das_lmax_floor_usd = v;
            }
            else if (flag.compare(0, kV2DasLmaxCapPrefix.size(), kV2DasLmaxCapPrefix) == 0)
            {
                double v = 0.0;
                std::istringstream stream(std::string(flag.substr(kV2DasLmaxCapPrefix.size())));
                if (!(stream >> v) || !std::isfinite(v) || v <= 0.0 || v > 1000.0)
                {
                    error = "--v2-das-lmax-cap-usd is USD in (0, 1000]";
                    return false;
                }
                cfg.v2_das_lmax_cap_usd = v;
            }
            else if (flag.compare(0, kV2DasTurnoverWindowPrefix.size(), kV2DasTurnoverWindowPrefix) == 0)
            {
                uint64_t v = 0;
                std::istringstream stream(std::string(flag.substr(kV2DasTurnoverWindowPrefix.size())));
                if (!(stream >> v) || v > 3600)
                {
                    error = "--v2-das-turnover-window-s is seconds in [0, 3600] (0 = turnover off)";
                    return false;
                }
                cfg.v2_das_turnover_window_s = v;
            }
            else if (flag.compare(0, kV2DasTurnoverRefPrefix.size(), kV2DasTurnoverRefPrefix) == 0)
            {
                double v = 0.0;
                std::istringstream stream(std::string(flag.substr(kV2DasTurnoverRefPrefix.size())));
                if (!(stream >> v) || !std::isfinite(v) || v <= 0.0 || v > 1000.0)
                {
                    error = "--v2-das-turnover-ref is R_ref in (0, 1000]";
                    return false;
                }
                cfg.v2_das_turnover_ref = v;
            }
            else if (flag.compare(0, kV2DasTurnoverExpPrefix.size(), kV2DasTurnoverExpPrefix) == 0)
            {
                double v = 0.0;
                std::istringstream stream(std::string(flag.substr(kV2DasTurnoverExpPrefix.size())));
                if (!(stream >> v) || !std::isfinite(v) || v <= 0.0 || v > 2.0)
                {
                    error = "--v2-das-turnover-exp is the exponent in (0, 2]";
                    return false;
                }
                cfg.v2_das_turnover_exp = v;
            }
            else if (flag.compare(0, kV2DasTurnoverFloorPrefix.size(), kV2DasTurnoverFloorPrefix) == 0)
            {
                double v = 0.0;
                std::istringstream stream(std::string(flag.substr(kV2DasTurnoverFloorPrefix.size())));
                if (!(stream >> v) || !std::isfinite(v) || v <= 0.0 || v > 1.0)
                {
                    error = "--v2-das-turnover-floor is m_floor in (0, 1]";
                    return false;
                }
                cfg.v2_das_turnover_floor = v;
            }
            else if (flag.compare(0, kV2DasTurnoverCapPrefix.size(), kV2DasTurnoverCapPrefix) == 0)
            {
                double v = 0.0;
                std::istringstream stream(std::string(flag.substr(kV2DasTurnoverCapPrefix.size())));
                if (!(stream >> v) || !std::isfinite(v) || v < 0.0 || v > 10.0)
                {
                    error = "--v2-das-turnover-cap is m_cap in [0, 10]";
                    return false;
                }
                cfg.v2_das_turnover_cap = v;
            }
            // H2 risk/exposure normalizer (replay-only, default off).
            else if (flag == "--v2-das-h2")
            {
                cfg.v2_das_h2 = true;
            }
            else if (flag.compare(0, kV2DasH2Prefix.size(), kV2DasH2Prefix) == 0)
            {
                int v = -1;
                std::istringstream stream(std::string(flag.substr(kV2DasH2Prefix.size())));
                if (!(stream >> v) || (v != 0 && v != 1))
                {
                    error = "--v2-das-h2 is a switch: 1 (H2 risk normalizer) or 0 (legacy DAS / off)";
                    return false;
                }
                cfg.v2_das_h2 = (v == 1);
            }
            else if (flag == "--v2-das-h2b")
            {
                cfg.v2_das_h2b = true;
            }
            else if (flag.compare(0, kV2DasH2bPrefix.size(), kV2DasH2bPrefix) == 0)
            {
                int v = -1;
                std::istringstream stream(std::string(flag.substr(kV2DasH2bPrefix.size())));
                if (!(stream >> v) || (v != 0 && v != 1))
                {
                    error = "--v2-das-h2b is a switch: 1 (H2b) or 0";
                    return false;
                }
                cfg.v2_das_h2b = (v == 1);
            }
            else if (flag.compare(0, kV2DasH2bFloorPrefix.size(), kV2DasH2bFloorPrefix) == 0)
            {
                double v = 0.0;
                std::istringstream stream(std::string(flag.substr(kV2DasH2bFloorPrefix.size())));
                if (!(stream >> v) || !std::isfinite(v) || v < 0.0 || v >= 0.9)
                {
                    error = "--v2-das-h2b-floor-frac is a fraction in [0, 0.9) of E_eff (H2c-1F uses 0.80)";
                    return false;
                }
                cfg.v2_das_h2b_floor_frac = v;
            }
            else if (flag.compare(0, kV2DasH2bDropCapPrefix.size(), kV2DasH2bDropCapPrefix) == 0)
            {
                double v = 0.0;
                std::istringstream stream(std::string(flag.substr(kV2DasH2bDropCapPrefix.size())));
                if (!(stream >> v) || !std::isfinite(v) || v < 0.0 || v >= 0.9)
                {
                    error = "--v2-das-h2b-drop-cap-frac is a fraction in [0, 0.9) (H2c-2C uses 0.25)";
                    return false;
                }
                cfg.v2_das_h2b_drop_cap_frac = v;
            }
            else if (flag.compare(0, kV2DasDepthWindowPrefix.size(), kV2DasDepthWindowPrefix) == 0)
            {
                uint64_t v = 0;
                std::istringstream stream(std::string(flag.substr(kV2DasDepthWindowPrefix.size())));
                if (!(stream >> v) || v > 3600)
                {
                    error = "--v2-das-depth-window-s is seconds in [0, 3600] (0 = raw depth, no median)";
                    return false;
                }
                cfg.v2_das_depth_window_s = v;
            }
            else if (flag.compare(0, kV2DasDepthMinSamplesPrefix.size(), kV2DasDepthMinSamplesPrefix) == 0)
            {
                uint64_t v = 0;
                std::istringstream stream(std::string(flag.substr(kV2DasDepthMinSamplesPrefix.size())));
                if (!(stream >> v) || v < 1 || v > 10000)
                {
                    error = "--v2-das-depth-min-samples is a sample count in [1, 10000]";
                    return false;
                }
                cfg.v2_das_depth_min_samples = v;
            }
            else if (flag.compare(0, kV2DasLmaxRateUpPrefix.size(), kV2DasLmaxRateUpPrefix) == 0)
            {
                double v = 0.0;
                std::istringstream stream(std::string(flag.substr(kV2DasLmaxRateUpPrefix.size())));
                if (!(stream >> v) || !std::isfinite(v) || v < 0.0 || v > 10.0)
                {
                    error = "--v2-das-lmax-rate-up-per-s is a relative rate in [0, 10] per second";
                    return false;
                }
                cfg.v2_das_lmax_rate_up_per_s = v;
            }
            else if (flag.compare(0, kV2DasLmaxRateDownPrefix.size(), kV2DasLmaxRateDownPrefix) == 0)
            {
                double v = 0.0;
                std::istringstream stream(std::string(flag.substr(kV2DasLmaxRateDownPrefix.size())));
                if (!(stream >> v) || !std::isfinite(v) || v < 0.0 || v >= 1.0)
                {
                    error = "--v2-das-lmax-rate-down-per-s is a relative rate in [0, 1) per second";
                    return false;
                }
                cfg.v2_das_lmax_rate_down_per_s = v;
            }
            else if (flag.compare(0, kV2DasExposureHeadroomPrefix.size(), kV2DasExposureHeadroomPrefix) == 0)
            {
                double v = 0.0;
                std::istringstream stream(std::string(flag.substr(kV2DasExposureHeadroomPrefix.size())));
                if (!(stream >> v) || !std::isfinite(v) || v < 0.0 || v >= 0.9)
                {
                    error = "--v2-das-exposure-headroom-frac is a fraction in [0, 0.9) of the exposure ceiling";
                    return false;
                }
                cfg.v2_das_exposure_headroom_frac = v;
            }
            else if (flag.compare(0, kFlowGuardPrefix.size(), kFlowGuardPrefix) == 0)
            {
                const std::string mode = std::string(flag.substr(kFlowGuardPrefix.size()));
                if (mode != "on" && mode != "off")
                {
                    error = "--flow-guard is on or off";
                    return false;
                }
                cfg.flow_guard = mode == "on";
            }
            else if (flag.compare(0, kTradeWindowPrefix.size(), kTradeWindowPrefix) == 0)
            {
                uint64_t window = 0;
                std::istringstream stream(flag.substr(kTradeWindowPrefix.size()));
                if (!(stream >> window) || window < 1 || window > 1000)
                {
                    error = "--trade-window is a trade count in [1, 1000]";
                    return false;
                }
                cfg.trade_window = window;
            }
            else if (flag.compare(0, kToxicityFlowThresholdPrefix.size(), kToxicityFlowThresholdPrefix) == 0)
            {
                double share = 0.0;
                std::istringstream stream(flag.substr(kToxicityFlowThresholdPrefix.size()));
                if (!(stream >> share) || !(share > 0.0) || share > 1.0)
                {
                    error = "--toxicity-flow-threshold is a share of one side's flow in (0, 1]";
                    return false;
                }
                cfg.toxicity_flow_threshold = share;
            }
            else if (flag.compare(0, kToxicityImbalancePrefix.size(), kToxicityImbalancePrefix) == 0)
            {
                double share = 0.0;
                std::istringstream stream(flag.substr(kToxicityImbalancePrefix.size()));
                if (!(stream >> share) || !(share > 0.0) || share > 1.0)
                {
                    error = "--toxicity-imbalance is a share of one side's flow in (0, 1], where 0.9 is a book whose "
                            "recent prints were 95 per cent one side";
                    return false;
                }
                cfg.toxicity_imbalance = share;
            }
            else if (flag.compare(0, kAsSkewPrefix.size(), kAsSkewPrefix) == 0)
            {
                // Avellaneda-Stoikov's `q*gamma*sigma^2*(T - t)`, with the greeks folded into one bps figure: what a
                // two-hour window can measure is one number, not two that cannot be told apart. Zero turns it off.
                double bps = 0.0;
                std::istringstream stream(flag.substr(kAsSkewPrefix.size()));
                if (!(stream >> bps) || bps < 0.0)
                {
                    error = "--as-skew-bps is the inventory skew at full inventory and a full session remaining, in bps; "
                            "zero turns it off and a negative skew leans the wrong way";
                    return false;
                }
                cfg.as_skew_bps = bps;
            }
                        else if (flag.compare(0, kRuntimeJsonPrefix.size(), kRuntimeJsonPrefix) == 0)
            {
                // The live session's state file (the plan's S5): written atomically at the heartbeat and every regime
                // transition, read by the health check. The path is the unit's, not the seat's trading configuration.
                cfg.runtime_json_path = std::string(flag.substr(kRuntimeJsonPrefix.size()));
                if (cfg.runtime_json_path.empty())
                {
                    error = "--runtime-json is the path the live session writes its state file to";
                    return false;
                }
            }
            else if (flag.compare(0, kSchedulePrefix.size(), kSchedulePrefix) == 0)
            {
                // Phase 5a: the regime table, `<start>-<stop>,<mode>,<clip>,<cap>,<spread>,<skew>` rows joined by ';'
                // (the live_config reader serializes the seat's `schedule:` block into this one argument). The tiling
                // is validated before the table is stored, so a gap is refused by name rather than at a boundary.
                cfg.schedule = std::string(flag.substr(kSchedulePrefix.size()));
                if (cfg.schedule.empty())
                {
                    error = "--schedule is the regime table, `<start>-<stop>,<mode>,<clip>,<cap>,<spread>,<skew>` rows "
                            "joined by ';'";
                    return false;
                }
            }
            else if (flag.compare(0, kSessionStartPrefix.size(), kSessionStartPrefix) == 0)
            {
                // The clock the time-decay counts forward from, in the wind-down's own `HH:MM` shape.
                const std::string clock = flag.substr(kSessionStartPrefix.size());
                const auto colon = clock.find(':');
                int hour = -1;
                int minute = -1;
                if (colon == std::string::npos ||
                    !(std::istringstream(clock.substr(0, colon)) >> hour) ||
                    !(std::istringstream(clock.substr(colon + 1)) >> minute) || hour < 0 || hour > 23 ||
                    minute < 0 || minute > 59)
                {
                    error = "--session-start is the UTC clock the time-decaying skew counts down from, as HH:MM (13:30)";
                    return false;
                }
                cfg.session_start_minute = static_cast<double>(hour * 60 + minute);
            }
            else if (flag.compare(0, kTrendSignalPrefix.size(), kTrendSignalPrefix) == 0)
            {
                const std::string source = flag.substr(kTrendSignalPrefix.size());
                if (source != "ewma" && source != "burst")
                {
                    error = "--trend-signal is ewma (the recorded cross) or burst (the jump plus displayed-depth "
                            "imbalance)";
                    return false;
                }
                cfg.trend_signal_burst = source == "burst";
            }
            else if (flag.compare(0, kTrendBurstPrefix.size(), kTrendBurstPrefix) == 0)
            {
                // `ticks=N,window_ms=W,obi=F,hold=VIEWS`, every key optional: the strategy's own defaults stay in force
                // for the keys not named, so `--trend-burst=` alone asks for the burst signal's shape and nothing else.
                const std::string text = flag.substr(kTrendBurstPrefix.size());
                std::istringstream fields(text);
                std::string field;
                while (std::getline(fields, field, ','))
                {
                    const std::size_t equals = field.find('=');
                    if (equals == std::string::npos)
                    {
                        error = "--trend-burst is ticks=T,window_ms=W,obi=F,hold=VIEWS";
                        return false;
                    }
                    const std::string key = field.substr(0, equals);
                    const std::string value = field.substr(equals + 1);
                    std::istringstream item(value);
                    double parsed = 0.0;
                    item >> parsed;
                    if (!item.eof()) item >> std::ws;
                    const bool valid = !item.fail() && item.eof() && parsed > 0.0 && parsed <= 1000000.0;
                    if (!valid)
                    {
                        error = "--trend-burst " + key + " must be a positive number";
                        return false;
                    }
                    if (key == "ticks")
                        cfg.trend_burst_ticks = parsed;
                    else if (key == "window_ms")
                        cfg.trend_burst_window_ms = static_cast<uint64_t>(parsed);
                    else if (key == "obi")
                    {
                        if (parsed > 1.0)
                        {
                            error = "--trend-burst obi is a share of one side's displayed depth, so at most 1";
                            return false;
                        }
                        cfg.trend_burst_obi = parsed;
                    }
                    else if (key == "hold")
                        cfg.trend_burst_hold_views = static_cast<uint64_t>(parsed);
                    else
                    {
                        error = "--trend-burst does not know '" + key + "'";
                        return false;
                    }
                }
            }
            else if (flag.compare(0, kInvAboveFracPrefix.size(), kInvAboveFracPrefix) == 0)
            {
                // The reduction slice's boundary: a fraction of the inventory cap, sampled where the pipeline sees the
                // position. 0 leaves the slice off, which is every recorded run, so no recorded line moves.
                std::istringstream stream(flag.substr(kInvAboveFracPrefix.size()));
                double value = 0.0;
                if (!(stream >> value) || value < 0.0 || value > 1.0)
                    error = "--inv-above-frac takes a fraction of the inventory cap in [0, 1]; 0 leaves the slice off";
                else
                    cfg.inv_above_frac = value;
            }
            else if (flag.compare(0, kCloseSidePrefix.size(), kCloseSidePrefix) == 0)
            {
                double ticks = 0.0;
                std::istringstream stream(flag.substr(kCloseSidePrefix.size()));
                if (!(stream >> ticks) || ticks < 0.0)
                {
                    error = "--close-side-ticks must not be negative";
                    return false;
                }
                cfg.close_side_ticks = ticks;
            }
            else if (flag.compare(0, kCloseFloorTicksPrefix.size(), kCloseFloorTicksPrefix) == 0)
            {
                double ticks = 0.0;
                std::istringstream stream(flag.substr(kCloseFloorTicksPrefix.size()));
                if (!(stream >> ticks) || !(ticks >= 0.0) || !std::isfinite(ticks))
                {
                    error = "--close-floor-ticks must be a finite number of ticks, zero or more";
                    return false;
                }
                cfg.close_floor_ticks = ticks;
            }
            else if (flag.compare(0, kCloseFloorFracPrefix.size(), kCloseFloorFracPrefix) == 0)
            {
                double frac = 0.0;
                std::istringstream stream(flag.substr(kCloseFloorFracPrefix.size()));
                if (!(stream >> frac) || !(frac >= 0.0) || !(frac <= 1.0))
                {
                    error = "--close-floor-frac is a fraction of the inventory limit, zero to one";
                    return false;
                }
                cfg.close_floor_frac = frac;
            }
            else if (flag.compare(0, kHighPriceShortCapPrefix.size(), kHighPriceShortCapPrefix) == 0)
            {
                const std::string value = flag.substr(kHighPriceShortCapPrefix.size());
                const auto colon = value.find(':');
                double price = 0.0;
                double frac = 0.0;
                bool parsed = colon != std::string::npos;
                if (parsed)
                {
                    std::istringstream price_stream(value.substr(0, colon));
                    std::istringstream frac_stream(value.substr(colon + 1));
                    parsed = (price_stream >> price) && (frac_stream >> frac);
                    if (parsed)
                    {
                        price_stream >> std::ws;
                        frac_stream >> std::ws;
                        parsed = price_stream.eof() && frac_stream.eof();
                    }
                }
                if (!parsed || !std::isfinite(price) || !std::isfinite(frac) || !(price > 0.0) || !(price < 1.0) ||
                    !(frac > 0.0) || !(frac <= 1.0))
                {
                    error = "--high-price-short-cap=<price>:<frac> is a binary reference price in (0, 1) and a short "
                            "cap in (0, 1] of the inventory limit (e.g. 0.55:0.25)";
                    return false;
                }
                cfg.high_price_short_cap_price = price;
                cfg.high_price_short_cap_frac = frac;
            }
            else if (flag.compare(0, kHighPriceShortCapDwellMsPrefix.size(), kHighPriceShortCapDwellMsPrefix) == 0)
            {
                const std::string value = flag.substr(kHighPriceShortCapDwellMsPrefix.size());
                bool parsed = !value.empty() && value.find_first_not_of("0123456789") == std::string::npos;
                uint64_t dwell_ms = 0;
                if (parsed)
                {
                    std::istringstream stream(value);
                    parsed = static_cast<bool>(stream >> dwell_ms);
                    if (parsed)
                    {
                        stream >> std::ws;
                        parsed = stream.eof();
                    }
                }
                if (!parsed || dwell_ms > 86'400'000ULL)
                {
                    error = "--high-price-short-cap-dwell-ms=N is an integer number of milliseconds, 0 to 86400000";
                    return false;
                }
                cfg.high_price_short_cap_dwell_ms = dwell_ms;
            }
            else if (flag.compare(0, kExitSizeFracPrefix.size(), kExitSizeFracPrefix) == 0)
            {
                double frac = 0.0;
                std::istringstream stream(flag.substr(kExitSizeFracPrefix.size()));
                if (!(stream >> frac) || !(frac >= 0.0) || !(frac <= 1.0))
                {
                    error = "--exit-size-frac is a fraction of the closing side's size, zero to one";
                    return false;
                }
                cfg.exit_size_frac = frac;
            }
            else if (flag.compare(0, kExitStateTicksPrefix.size(), kExitStateTicksPrefix) == 0)
            {
                double ticks = 0.0;
                std::istringstream stream(flag.substr(kExitStateTicksPrefix.size()));
                if (!(stream >> ticks) || !(ticks >= 0.0) || !std::isfinite(ticks))
                {
                    error = "--exit-state-ticks must be a finite number of ticks, zero or more";
                    return false;
                }
                cfg.exit_state_ticks = ticks;
            }
            else if (flag.compare(0, kExitStateFracPrefix.size(), kExitStateFracPrefix) == 0)
            {
                double frac = 0.0;
                std::istringstream stream(flag.substr(kExitStateFracPrefix.size()));
                if (!(stream >> frac) || !(frac >= 0.0) || !(frac <= 1.0))
                {
                    error = "--exit-state-frac is a fraction of the inventory limit, zero to one";
                    return false;
                }
                cfg.exit_state_frac = frac;
            }
            else if (flag.compare(0, kEntryWidenTicksPrefix.size(), kEntryWidenTicksPrefix) == 0)
            {
                double ticks = 0.0;
                std::istringstream stream(flag.substr(kEntryWidenTicksPrefix.size()));
                if (!(stream >> ticks) || !(ticks >= 0.0) || !std::isfinite(ticks))
                {
                    error = "--entry-widen-ticks must be a finite number of ticks, zero or more";
                    return false;
                }
                cfg.entry_widen_ticks = ticks;
            }
            else if (flag.compare(0, kEntryWidenFracPrefix.size(), kEntryWidenFracPrefix) == 0)
            {
                double frac = 0.0;
                std::istringstream stream(flag.substr(kEntryWidenFracPrefix.size()));
                if (!(stream >> frac) || !(frac >= 0.0) || !(frac <= 1.0))
                {
                    error = "--entry-widen-frac is a fraction of the inventory limit, zero to one";
                    return false;
                }
                cfg.entry_widen_frac = frac;
            }
            else if (flag.compare(0, kQueueChunksPrefix.size(), kQueueChunksPrefix) == 0)
            {
                uint64_t chunks = 0;
                if (!parse_unsigned(flag.substr(kQueueChunksPrefix.size()), chunks) ||
                    chunks == 0)
                {
                    error = "--queue-chunks must be a positive integer";
                    return false;
                }
                cfg.queue_lump_chunks = chunks;
            }
            else if (flag.compare(0, kQueueSeedPrefix.size(), kQueueSeedPrefix) == 0)
            {
                if (!parse_unsigned(flag.substr(kQueueSeedPrefix.size()), cfg.queue_seed))
                {
                    error = "--queue-seed must be a non-negative integer";
                    return false;
                }
            }
            else if (flag.compare(0, kArrivalSharePrefix.size(), kArrivalSharePrefix) == 0)
            {
                double share = 0.0;
                std::istringstream stream(flag.substr(kArrivalSharePrefix.size()));
                if (!(stream >> share) || share < 0.0 || share > 1.0)
                {
                    error = "--arrival-share must be a number between 0 and 1";
                    return false;
                }
                cfg.arrival_share = share;
            }
            else if (flag.compare(0, kTraceOrderPrefix.size(), kTraceOrderPrefix) == 0)
            {
                if (!parse_unsigned(flag.substr(kTraceOrderPrefix.size()), cfg.trace_order))
                {
                    error = "--trace-order must be a non-negative integer";
                    return false;
                }
            }
            else if (flag.compare(0, kFundingRatesPrefix.size(), kFundingRatesPrefix) == 0)
            {
                cfg.funding_rates_path = flag.substr(kFundingRatesPrefix.size());
                if (cfg.funding_rates_path.empty())
                {
                    error = "--funding-rates needs a file path";
                    return false;
                }
            }
            else if (flag.compare(0, kMakerFeePrefix.size(), kMakerFeePrefix) == 0)
            {
                std::istringstream stream(flag.substr(kMakerFeePrefix.size()));
                if (!(stream >> cfg.maker_fee_rate))
                {
                    error = "--maker-fee-rate must be a number, and may be negative for a rebate";
                    return false;
                }
                cfg.has_maker_fee_rate = true;
            }
            else if (flag.compare(0, kFeeSchedulePrefix.size(), kFeeSchedulePrefix) == 0)
            {
                // Comma separated key=value pairs, because the terms arrive together: one flag that names all
                // five keeps a sensitivity run to one command line, and a run that names a subset is priced
                // under that subset with the rest at zero rather than under a half remembered default.
                std::stringstream items(flag.substr(kFeeSchedulePrefix.size()));
                std::string item;
                while (std::getline(items, item, ','))
                {
                    const std::size_t equals = item.find('=');
                    if (equals == std::string::npos)
                    {
                        error = "--fee-schedule wants key=value pairs separated by commas";
                        return false;
                    }
                    const std::string key = item.substr(0, equals);
                    double value = 0.0;
                    std::istringstream value_stream(item.substr(equals + 1));
                    if (!(value_stream >> value))
                    {
                        error = "--fee-schedule value for " + key + " must be a number";
                        return false;
                    }
                    if (key == "min")
                        cfg.fee_schedule.min_commission_per_order = value;
                    else if (key == "regulatory")
                        cfg.fee_schedule.regulatory_fee_rate = value;
                    else if (key == "clearing")
                        cfg.fee_schedule.clearing_fee_per_share = value;
                    else if (key == "audit")
                        cfg.fee_schedule.audit_fee_per_share = value;
                    else if (key == "rebate")
                        cfg.fee_schedule.maker_rebate_per_share = value;
                    else if (key == "commission")
                    {
                        cfg.fee_schedule.commission_per_share = value;
                        cfg.fee_schedule.has_commission_per_share = true;
                    }
                    else
                    {
                        error = "--fee-schedule keys are min, regulatory, clearing, audit, rebate and commission";
                        return false;
                    }
                }
                cfg.has_fee_schedule = true;
            }
            else
            {
                error = "optional replay flags must be --no-output, --fast-validation, "
                        "--profile-stages[=interval], --live-pacing[=speed], --order-size=N, --inventory-limit=N, "
                        "--max-position=N, --base-spread-ticks=N, --refresh-price-ticks=N, "
                        "--queue-chunks=N, --queue-seed=N, --arrival-share=X, --order-latency-us=N, "
                        "--cancel-latency-us=N, --trace-order=N, --funding-rates=FILE, --maker-fee-rate=R, "
                        "--fee-schedule=KEY=VALUE[,KEY=VALUE], "
                        "--markout-cover, --metrics, --markout-horizon=N, --parent=SIDE:QUANTITY:SECONDS, "
                        "--algo=market|twap:N|pov:X, --algo-entry=cross|post:SECONDS, --flatten-band=N, "
                        "--symbol-b=SYM with --trades-b=FILE and --depth-b=FILE, "
                        "--snapshot-out=FILE or --snapshot-in=FILE, --post-only, --close-out, or "
                        "--paper-broker with one of its faults";
                return false;
            }
        }
        // The reduction slice's boundary is a fraction *of the cap*, so a run that names the fraction and no cap has a
        // boundary of nothing -- refused here rather than measured as a silent zero.
        if (cfg.inv_above_frac > 0.0 && cfg.inventory_limit_override <= 0)
        {
            error = "--inv-above-frac is a fraction of the inventory cap, and this command line names no "
                    "--inventory-limit: the boundary would be a fraction of nothing";
            return false;
        }
        // The halt has two forms and exactly one may be named. They are the same rule written on different rulers, and
        // naming both would leave the run reading one of them silently -- a row whose threshold cannot be restated from
        // its own command line. Measured 2026-11-29: one tick is 5.26 bps on UP at 0.19 and 0.08 bps on a 6421-mid
        // instrument with a 0.5 tick, so the same number halts on ordinary noise on one and never on the other.
        // The tick threshold's default is the engine's 9.0 (D4 alignment), so "both" means both rulers were *named*
        // positive: --pause-bps-per-second=60 alone is valid and takes the bps branch; an explicit tick 0 beside it is
        // the off sentinel; naming tick 9 (or any positive tick) and bps positive is refused in either order.
        if (cfg.pause_ticks_per_second_set && cfg.pause_ticks_per_second > 0.0 && cfg.pause_bps_per_second > 0.0)
        {
            error = "--pause-ticks-per-second and --pause-bps-per-second are one halt in two units: name one, because a "
                    "run has to say which ruler its number was measured on";
            return false;
        }
        // The replay-only floor is a third term under the tick ruler only: it is not a second ruler and cannot be
        // named beside the bps ruler or with the tick ruler switched off (explicit 0).
        if (cfg.pause_floor_bps > 0.0 && cfg.pause_bps_per_second > 0.0)
        {
            error = "--pause-floor-bps is a bps floor under the tick ruler: name it with --pause-ticks-per-second, "
                    "not --pause-bps-per-second";
            return false;
        }
        if (cfg.pause_floor_bps > 0.0 && cfg.pause_ticks_per_second <= 0.0)
        {
            error = "--pause-floor-bps needs a positive --pause-ticks-per-second ruler (the floor sits under it)";
            return false;
        }
        // The same rule for the forced-flow trigger: ticks, bps and the tick-scaled ruler are one threshold on three
        // rulers, and naming two would leave the run silently reading one. The tick/bps pair keeps its own sentence.
        if (cfg.jump_ticks > 0.0 && cfg.jump_bps > 0.0)
        {
            error = "--jump-ticks and --jump-bps are one trigger in two units: name one, because a run has to say which "
                    "ruler its number was measured on";
            return false;
        }
        if (cfg.jump_bps_per_tick > 0.0 && (cfg.jump_ticks > 0.0 || cfg.jump_bps > 0.0))
        {
            error = "--jump-bps-per-tick is the tick-scaled ruler and cannot be named with --jump-ticks or --jump-bps: "
                    "name one ruler, because a run has to say which threshold it measured";
            return false;
        }
        // The refresh threshold and the A-S volatility reference each have a tick-count and a bps ruler. They are the
        // same rule written on two units, so naming both would leave the run silently reading one: the tick form
        // becomes 10x narrower in bps when a venue tick goes 0.0001 -> 0.00001, which is why the bps form exists.
        if (cfg.refresh_price_bps > 0.0 && cfg.refresh_price_ticks_override > 0)
        {
            error = "--refresh-price-bps and --refresh-price-ticks are one refresh threshold in two units: name one, "
                    "because a run has to say which ruler it measured";
            return false;
        }
        if (cfg.refresh_floor_bps > 0.0 && cfg.refresh_price_bps > 0.0)
        {
            error = "--refresh-floor-bps is a bps floor under the tick ruler: name it with --refresh-price-ticks, "
                    "not --refresh-price-bps";
            return false;
        }
        if (cfg.as_skew_vol_scale_ref_bps > 0.0 && cfg.as_skew_vol_scale_ref > 0.0)
        {
            error = "--as-skew-vol-scale-ref-bps and --as-skew-vol-scale-ref are one volatility reference in two units: "
                    "name one, because a run has to say which speed the reference is measured in";
            return false;
        }
        // The second book. Three flags that only mean anything together: a symbol with no files to replay, or
        // files with no symbol, is half a book, and reporting it as a run that traded one instrument would hide
        // the mistake rather than make it.
        const bool second_book_named =
            !cfg.symbol_b.empty() || !cfg.trades_b_path.empty() || !cfg.depth_b_path.empty();
        if (second_book_named)
        {
            if (cfg.mode != AppMode::L2Replay)
            {
                error = "a second book is an l2_replay run: a live session reads one socket, and the "
                        "single-instrument replay modes take one symbol";
                return false;
            }
            if (cfg.symbol_b.empty() || cfg.trades_b_path.empty() || cfg.depth_b_path.empty())
            {
                error = "a second book needs --symbol-b, --trades-b and --depth-b: a symbol without its files, or "
                        "files without a symbol, is not a book";
                return false;
            }
            if (cfg.symbol_b == cfg.symbol)
            {
                error = "a second book needs a different --symbol-b: the same symbol twice would be one position "
                        "with two owners rather than two legs";
                return false;
            }
            for (const std::string& path : {cfg.trades_b_path, cfg.depth_b_path})
            {
                if (!std::filesystem::is_regular_file(to_abs_path(path)))
                {
                    error = "second book input file does not exist: " + to_abs_path(path);
                    return false;
                }
            }
            // The four things a second book cannot carry, each refused for its own reason rather than ignored:
            // a knob that configures a layer the run does not build makes a two-book run and a one-book run
            // with the same numbers look alike.
            if (cfg.paper_broker || cfg.order_gateway)
            {
                error = "the paper broker and the order gateway wrap one venue; a two-symbol run builds one venue "
                        "per symbol, and the wrapper is not per leg yet";
                return false;
            }
            if (cfg.metrics)
            {
                error = "--metrics samples one account's equity series; with two books the sampler would run "
                        "twice per event, and [PERFORMANCE] would describe a book that does not exist";
                return false;
            }
            if (cfg.has_parent)
            {
                error = "--parent works one order on one book: two books have two arrival prices and the "
                        "[EXECUTION_ALGO] line has room for one of them";
                return false;
            }
            if (!cfg.record_prefix.empty())
            {
                error = "--record writes one stream in the replay shapes, and replaying a two-symbol recording "
                        "would read both instruments into the single book a replay builds";
                return false;
            }
            if (!cfg.funding_rates_path.empty())
            {
                error = "--funding-rates names one history for one instrument; a two-symbol run needs one "
                        "history per leg, which is a shape the flag does not have yet";
                return false;
            }
            if (cfg.settle_residual)
            {
                error = "--settle-residual prices one book's handover, and a two-book run has two to settle";
                return false;
            }
        }
        if (cfg.close_out_cross_bps > 0.0 && !cfg.close_out)
        {
            error = "--close-out-cross-bps needs --close-out: there is no exit to price without it";
            return false;
        }
        // The effective venue tick override is a replay's tool: a live session reads the compiled spec tick (the
        // profile carries no tick key), and a two-book replay has two venues whose ticks one override cannot name.
        if (cfg.has_venue_tick_size || cfg.venue_tick_ack)
        {
            if (cfg.mode != AppMode::L2Replay && cfg.mode != AppMode::Replay)
            {
                error = "--venue-tick-size and --venue-tick-ack are replay-only: a live session uses the compiled "
                        "spec tick, and a profile carries no tick key";
                return false;
            }
            if (cfg.venue_tick_ack && !cfg.has_venue_tick_size)
            {
                error = "--venue-tick-ack acknowledges a --venue-tick-size override; name that flag too";
                return false;
            }
            if (cfg.has_venue_tick_size && !cfg.symbol_b.empty())
            {
                error = "--venue-tick-size names one venue tick; a two-book replay has two, which is a shape the "
                        "flag does not have yet";
                return false;
            }
            if (cfg.has_venue_tick_size)
            {
                InstrumentSpec compiled;
                if (instrument_spec_of(cfg.symbol, compiled))
                {
                    const double tolerance = 1e-12 * std::max(1.0, compiled.tick_size);
                    if (std::abs(cfg.venue_tick_size - compiled.tick_size) > tolerance && !cfg.venue_tick_ack)
                    {
                        error = "--venue-tick-size=" + std::to_string(cfg.venue_tick_size) +
                                " differs from the compiled spec tick " + std::to_string(compiled.tick_size) +
                                " for " + cfg.symbol +
                                "; pass --venue-tick-ack to acknowledge the override (the run then logs a [TICK] "
                                "alert and uses the supplied tick), or update the InstrumentSpec";
                        return false;
                    }
                }
            }
        }
        if (cfg.fast_validation && !is_l2_family)
        {
            error = "--fast-validation is only supported by l2_replay or ws";
            return false;
        }
        // A session snapshot belongs to one account and one record per book: a two-symbol run writes and resumes two
        // of them, each with its own clock, id sequence and working orders. A live session has no replay clock to
        // resume against, which is why the mode is refused rather than the second book.
        if (!cfg.snapshot_out_path.empty() || !cfg.snapshot_in_path.empty())
        {
            if (cfg.mode != AppMode::L2Replay)
            {
                error = "--snapshot-out and --snapshot-in are l2_replay flags: a session is written and resumed "
                        "against a replay's own clock";
                return false;
            }
            if (!cfg.snapshot_in_path.empty() && cfg.order_gateway)
            {
                error = "--snapshot-in cannot be combined with --order-gateway: the gateway's own table is client "
                        "state that a resumed process does not have, so its cancel of an inherited order would "
                        "never reach the venue";
                return false;
            }
            if (!cfg.snapshot_in_path.empty() &&
                !std::filesystem::is_regular_file(to_abs_path(cfg.snapshot_in_path)))
            {
                error = "session snapshot does not exist: " + to_abs_path(cfg.snapshot_in_path);
                return false;
            }
        }
        // The segmented-session carry is a replay research mode: it changes what a schedule's internal standby gap
        // does, so it needs a schedule to act on, and it is refused by name on a live venue or a recorded order leg
        // (the live process is restarted between sessions and the snapshot is the live handover, not this flag).
        if (cfg.continuous_replay)
        {
            if (cfg.mode != AppMode::L2Replay || cfg.live_orders)
            {
                error = "--continuous-replay is replay-only: carrying a segmented session's position, entry, aging "
                        "clock, budget and view state across an internal standby gap is an l2_replay research mode, "
                        "not a live key";
                return false;
            }
            if (cfg.schedule.empty())
            {
                error = "--continuous-replay carries state across a schedule's internal standby boundary; it needs "
                        "--schedule";
                return false;
            }
        }
        // The order leg is one file per venue, so it belongs to a run that has exactly one: a two-book run has two
        // engines and would need two recordings, which is a shape the flag does not have yet. Every other mode has
        // no venue to record at all.
        // The live order leg. The endpoint, the cap and the opt-in are one decision, so a run that names one of them
        // without the others has asked for something that cannot be what it meant: an endpoint that reaches no venue,
        // or a live leg with no cap of its own, which is the case ADR 0005 decision 4 exists to forbid.
        if (cfg.live_orders)
        {
            if (!is_l2_family)
            {
                error = "--live-orders is l2_replay and ws only: it replaces the run's venue with a socket";
                return false;
            }
            if (cfg.venue_endpoint.empty())
            {
                error = "--live-orders needs --venue-endpoint=HOST:PORT: the relay's order channel is named, not guessed";
                return false;
            }
            if (cfg.venue_max_orders == 0)
            {
                error = "--live-orders needs --venue-max-orders=N, the adapter's own cap: the pipeline's limits "
                        "protect against a strategy, and this one protects against the adapter and the strategy "
                        "disagreeing about what was sent";
                return false;
            }
            if (!cfg.trades_b_path.empty() || !cfg.depth_b_path.empty())
            {
                error = "--live-orders names one venue, and a two-book run has two engines";
                return false;
            }
        }
        else if (!cfg.venue_endpoint.empty() || cfg.venue_max_orders != 0 ||
                 cfg.venue_orders_per_second != 0 || cfg.venue_max_notional_usd != 0.0)
        {
            error = "--venue-endpoint, --venue-max-orders, --venue-orders-per-second and --venue-max-notional are "
                    "part of --live-orders: without it the venue is the in-process matcher, and an endpoint that "
                    "reaches nothing is worse than no flag";
            return false;
        }
        if (!cfg.ml_flat_model_path.empty())
        {
            if (cfg.mode != AppMode::L2Replay)
            {
                error = "--ml-toxicity-flat-model is l2_replay only: the bundle's fold windows are the replay clock's";
                return false;
            }
            if (cfg.live_orders)
            {
                error = "--ml-toxicity-flat-model is replay-only: the v2 model has no live cell until the owner "
                        "promotes one, and a live seat keeps the compile-time model it was sized on";
                return false;
            }
        }
        // The B5 imbalance guard is a replay arm: the live-key schema does not carry it, and a live run (ws or
        // --live-orders) is refused by name rather than silently ignored. A ws rehearsal or a live seat has no B5 cell
        // until the owner promotes one after the OOS read.
        if (cfg.obi_cancel_threshold > 0.0)
        {
            if (cfg.mode != AppMode::L2Replay)
            {
                error = "--obi-cancel-threshold is replay-only: the B5 guard is the replay arm's, and a live key does "
                        "not carry it";
                return false;
            }
            if (cfg.live_orders)
            {
                error = "--obi-cancel-threshold is replay-only: a live seat has no B5 cell until the owner promotes "
                        "one";
                return false;
            }
        }
        if (!cfg.order_log_path.empty())
        {
            if (!is_l2_family)
            {
                error = "--record-orders is l2_replay and ws only: it writes the order leg of a session";
                return false;
            }
            if (!cfg.trades_b_path.empty() || !cfg.depth_b_path.empty())
            {
                error = "--record-orders names one prefix for one venue, and a two-book run has two engines";
                return false;
            }
        }
        // The book-side queue columns are written into the order record; without one there is no row to carry them,
        // and a switch that silently wrote nothing would be a run whose flag said one thing and did another.
        if (cfg.log_queue_book && cfg.order_log_path.empty())
        {
            error = "--log-book-queue adds the book-side queue columns to the order record; it needs --record-orders";
            return false;
        }
        // The V1 shadow columns append after the book-side five; a shadow shape without the book shape would be a
        // third header with no cells to follow, and the reader's 36-column contract is the pair.
        if (cfg.log_shadow_state && cfg.order_log_path.empty())
        {
            error = "--log-shadow-state adds the V1 shadow columns to the order record; it needs --record-orders";
            return false;
        }
        if (cfg.log_shadow_state && !cfg.log_queue_book)
        {
            error = "--log-shadow-state appends after the five book-side queue columns; it needs --log-book-queue";
            return false;
        }
        // A recorded order leg replayed as the venue. It is the other half of the same opt-in: the file is what
        // `--record-orders` wrote, and the run is the session that wrote it. Two refusals follow from that -- a live
        // venue would be a second venue, and recording the replay would write a second file of the same session --
        // and a missing file is an error naming the path rather than a run that quotes nothing at all.
        if (cfg.target_notional_usd > 0.0 || cfg.own_share_cap > 0.0 || cfg.q_med_window_sec != 60.0 ||
            cfg.skew_curve != "linear" || cfg.skew_power != 2.0 || cfg.skew_knee_frac != 0.5 ||
            cfg.delta0_spread || cfg.l5_guard || cfg.dyn_budget)
        {
            const bool l2_maker = cfg.strategy_name == "l2" || cfg.strategy_name == "passive_l2" ||
                                  cfg.strategy_name == "l2_baseline" || cfg.strategy_name == "l2_depth" ||
                                  cfg.strategy_name == "l2_micro" || cfg.strategy_name == "l2_flow" ||
                                  cfg.strategy_name == "flow_aware_l2" || cfg.strategy_name == "l2_onesided" ||
                                  cfg.strategy_name == "inventory_aware_l2" || cfg.strategy_name == "active_l2" ||
                                  cfg.strategy_name == "adaptive_l2";
            if (!l2_maker)
            {
                error = "--target-notional-usd/--own-share-cap/--q-med-window-sec/--skew-curve/--delta0-spread/"
                        "--l5-guard/--dyn-budget act on the l2 maker's quotes: use an l2 maker strategy "
                        "(--strategy=active_l2, or another l2 maker)";
                return false;
            }
        }
        if (!cfg.order_replay_path.empty())
        {
            if (!is_l2_family)
            {
                error = "--replay-orders is l2_replay and ws only: it replaces the run's venue with a recorded one";
                return false;
            }
            if (cfg.live_orders)
            {
                error = "--replay-orders and --live-orders are two venues: a replay answers from a file and a live "
                        "leg from a socket";
                return false;
            }
            if (cfg.target_notional_usd > 0.0 || cfg.own_share_cap > 0.0 || cfg.q_med_window_sec != 60.0 ||
                cfg.skew_curve != "linear" || cfg.skew_power != 2.0 || cfg.skew_knee_frac != 0.5 ||
                cfg.delta0_spread || cfg.l5_guard || cfg.dyn_budget)
            {
                error = "--replay-orders replays the recorded orders, so the I1/I2/I3 quote policy flags "
                        "(--target-notional-usd/--own-share-cap/--q-med-window-sec/--skew-curve/--delta0-spread/"
                        "--l5-guard/--dyn-budget) have nothing to act on: run a normal l2_replay with --record-orders "
                        "instead";
                return false;
            }
            if (!cfg.order_log_path.empty())
            {
                error = "--replay-orders and --record-orders would write the session being replayed, which is a "
                        "second file of the same answers";
                return false;
            }
            if (!cfg.trades_b_path.empty() || !cfg.depth_b_path.empty())
            {
                error = "--replay-orders names one recording for one venue, and a two-book run has two engines";
                return false;
            }
            const std::string recording = to_abs_path(cfg.order_replay_path) + "_orders.csv";
            if (!std::filesystem::is_regular_file(recording))
            {
                error = "order recording does not exist: " + recording;
                return false;
            }
        }
        if (cfg.profile_sample_interval > 0 && !is_l2_family)
        {
            error = "--profile-stages is only supported by l2_replay or ws";
            return false;
        }
        if (cfg.live_pacing && cfg.mode != AppMode::L2Replay)
        {
            // A live socket is paced by the venue, not by a file's clock, so pacing has no meaning
            // there and is refused rather than silently ignored.
            error = "--live-pacing is only supported by l2_replay";
            return false;
        }
        if (cfg.markout_cover && !is_l2_family)
        {
            error = "--markout-cover is only supported by l2_replay or ws";
            return false;
        }
        if (cfg.has_parent && !is_l2_family && cfg.mode != AppMode::Replay)
        {
            error = "--parent is supported by replay, l2_replay and ws: each has a touch to cross and an event "
                    "clock to measure against";
            return false;
        }
        if (cfg.has_parent && cfg.strategy_name != "execution_l2")
        {
            error = "--parent needs the execution_l2 strategy: the schedule is what works the order";
            return false;
        }
        if (!cfg.has_parent && cfg.strategy_name == "execution_l2")
        {
            error = "execution_l2 needs --parent=SIDE:QUANTITY:SECONDS: there is nothing to execute";
            return false;
        }
        if (cfg.has_parent && cfg.mode == AppMode::Replay && cfg.algo != "market")
        {
            // The L1 touch callback carries no timestamp, so a schedule that spaces slices by market time has
            // no clock to space them on and would silently emit one child. Refused rather than half-run.
            error = "a time-sliced --algo needs the L2 path: the replay mode's touch callback carries no clock, "
                    "so only --algo=market can run there";
            return false;
        }
        if (!cfg.has_parent && cfg.algo_entry != "cross")
        {
            error = "--algo-entry configures how a parent is worked and needs --parent";
            return false;
        }
        if (cfg.flatten_band > 0 && !is_l2_family)
        {
            error = "--flatten-band is only supported by l2_replay or ws, whose decision layer carries "
                    "the band";
            return false;
        }
        if (cfg.close_floor_ticks > 0.0 && !is_l2_family)
        {
            error = "--close-floor-ticks is the l2 maker's exit geometry; it needs l2_replay or ws";
            return false;
        }
        if (cfg.close_floor_frac > 0.0 && cfg.close_floor_ticks <= 0.0)
        {
            error = "--close-floor-frac needs --close-floor-ticks (a fraction with no floor is no floor)";
            return false;
        }
        if ((cfg.high_price_short_cap_price > 0.0 || cfg.high_price_short_cap_frac > 0.0) && !is_l2_family)
        {
            error = "--high-price-short-cap is the l2 maker's high-price short-inventory cap; it needs l2_replay or ws";
            return false;
        }
        if ((cfg.high_price_short_cap_price > 0.0) != (cfg.high_price_short_cap_frac > 0.0))
        {
            error = "--high-price-short-cap needs both a price and a fraction (price:frac)";
            return false;
        }
        if (cfg.high_price_short_cap_dwell_ms > 0 && !(cfg.high_price_short_cap_price > 0.0))
        {
            error = "--high-price-short-cap-dwell-ms needs --high-price-short-cap=price:frac";
            return false;
        }
        if (cfg.high_price_short_cap_dwell_ms > 86'400'000ULL)
        {
            error = "--high-price-short-cap-dwell-ms is an integer number of milliseconds, 0 to 86400000";
            return false;
        }
        if ((cfg.exit_size_frac > 0.0 || cfg.exit_size_frac < 0.0) && !is_l2_family)
        {
            error = "--exit-size-frac is the l2 maker's deep-band size rule; it needs l2_replay or ws";
            return false;
        }
        if (cfg.entry_widen_ticks > 0.0 && !is_l2_family)
        {
            error = "--entry-widen-ticks is the l2 maker's deep-band entry geometry; it needs l2_replay or ws";
            return false;
        }
        if (cfg.exit_size_frac > 0.0 && (cfg.exit_state_frac <= 0.0 || cfg.exit_state_frac > 1.0))
        {
            error = "--exit-size-frac needs --exit-state-frac in (0, 1]";
            return false;
        }
        if (cfg.entry_widen_ticks > 0.0 && (cfg.entry_widen_frac <= 0.0 || cfg.entry_widen_frac > 1.0))
        {
            error = "--entry-widen-ticks needs --entry-widen-frac in (0, 1]";
            return false;
        }
        if ((cfg.state_routed_exit || cfg.state_routed_no_taker) && !is_l2_family)
        {
            error = "--state-routed-exit is the l2 maker's state machine; it needs l2_replay or ws";
            return false;
        }
        if (cfg.state_routed_no_taker && !cfg.state_routed_exit)
        {
            error = "--state-routed-no-taker is the state machine's ablation; it needs --state-routed-exit";
            return false;
        }
        if ((cfg.layer_gate_pos_frac > 0.0 || cfg.aging_add_stop_s > 0.0 || cfg.aging_walk_s > 0.0 ||
             cfg.aging_taker_s > 0.0 || cfg.aging_taker_slice_ct > 0) &&
            !is_l2_family)
        {
            error = "--layer-gate-pos-frac and --aging-* are the l2 maker's inventory rules; they need l2_replay or ws";
            return false;
        }
        if (cfg.aging_taker_slice_ct > 0 && cfg.aging_taker_s <= 0.0)
        {
            error = "--aging-taker-slice-ct needs --aging-taker-s";
            return false;
        }
        if (cfg.aging_add_stop_s > 0.0 && cfg.aging_walk_s > 0.0 && cfg.aging_walk_s < cfg.aging_add_stop_s)
        {
            error = "--aging-walk-s must not be earlier than --aging-add-stop-s";
            return false;
        }
        if (cfg.aging_add_stop_s > 0.0 && cfg.aging_taker_s > 0.0 && cfg.aging_taker_s < cfg.aging_add_stop_s)
        {
            error = "--aging-taker-s must not be earlier than --aging-add-stop-s";
            return false;
        }
        if (cfg.aging_walk_s > 0.0 && cfg.aging_taker_s > 0.0 && cfg.aging_taker_s < cfg.aging_walk_s)
        {
            error = "--aging-taker-s must not be earlier than --aging-walk-s";
            return false;
        }

        // NES native Phase 0 guards: the clocks, activity parameters and budget are live keys since
        // research/up-live-keys (the diffusion threshold, min-adverse conjunction and min-s floor remain replay-only);
        // every named clock needs the inputs its formula reads, and the default-off path stays untouched.
        {
            const bool activity_used = cfg.aging_add_stop_clock == "activity" ||
                                       (cfg.aging_budget_u_s > 0.0 && cfg.aging_budget_clock == "activity");
            const bool activity_params_set = cfg.aging_activity_short_s != 60.0 || cfg.aging_activity_median_s != 900.0 ||
                                             cfg.aging_activity_lo != 0.25 || cfg.aging_activity_hi != 4.0;
            const bool budget_used = cfg.aging_budget_u_s > 0.0;
            const bool budget_params_set = cfg.aging_budget_taper_p != 2.0 || cfg.aging_budget_taper_min != 0.0 ||
                                           cfg.aging_budget_clock != "wall" || cfg.aging_budget_tick_scale != "linear";
            const bool replay_only_clock = cfg.aging_add_stop_min_adverse_bps > 0.0 ||
                                           cfg.aging_add_stop_diffusion_k > 0.0 || cfg.aging_add_stop_min_s != 60.0;
            if (replay_only_clock && (cfg.mode != AppMode::L2Replay || cfg.live_orders))
            {
                error = "--aging-add-stop-min-adverse-bps, --aging-add-stop-diffusion-k and --aging-add-stop-min-s are "
                        "replay-only: the diffusion threshold, the adverse conjunction and the diffusion floor are the "
                        "replay arm's, and no live key carries them";
                return false;
            }
            if (!(cfg.aging_add_stop_min_s > 0.0) || !(cfg.aging_add_stop_max_s > 0.0) ||
                cfg.aging_add_stop_min_s >= cfg.aging_add_stop_max_s)
            {
                error = "--aging-add-stop-min-s must be positive and less than --aging-add-stop-max-s (defaults 60 and 1800 s)";
                return false;
            }
            if (cfg.aging_add_stop_min_adverse_bps > 0.0 && cfg.aging_add_stop_s <= 0.0 &&
                cfg.aging_add_stop_diffusion_k <= 0.0 && cfg.aging_add_stop_tick_scale.empty())
            {
                error = "--aging-add-stop-min-adverse-bps needs a stop threshold to qualify: name --aging-add-stop-s=S "
                        "or --aging-add-stop-diffusion-k=K>0 or --aging-add-stop-tick-scale";
                return false;
            }
            if (cfg.aging_add_stop_diffusion_k > 0.0 && !cfg.aging_add_stop_tick_scale.empty())
            {
                error = "--aging-add-stop-tick-scale and --aging-add-stop-diffusion-k are two threshold clocks; name one";
                return false;
            }
            if (cfg.aging_add_stop_diffusion_k > 0.0 && !(cfg.base_spread_bps > 0.0))
            {
                error = "--aging-add-stop-diffusion-k needs a fixed bps quote distance: pass --quote-distance-bps>0 "
                        "so d_eff = max(min_ticks, round(quote_distance_bps/tick_bps))*tick_bps (min_ticks 2, or 1 "
                        "under --venue-tick-size) can be derived";
                return false;
            }
            if (!cfg.aging_add_stop_tick_scale.empty())
            {
                if (!(cfg.aging_add_stop_s > 0.0))
                {
                    error = "--aging-add-stop-tick-scale needs --aging-add-stop-s=TAU0>0 as its base window tau0";
                    return false;
                }
                if (!(cfg.base_spread_bps > 0.0))
                {
                    error = "--aging-add-stop-tick-scale needs --quote-distance-bps>0 as its d_target; base_spread_ticks, "
                            "delta0 and the default spread have no quote_distance_bps to convert";
                    return false;
                }
                if (cfg.aging_add_stop_max_s < cfg.aging_add_stop_s)
                {
                    error = "--aging-add-stop-max-s must be at least --aging-add-stop-s (the tau0 floor) when "
                            "--aging-add-stop-tick-scale is set";
                    return false;
                }
            }
            if (cfg.aging_add_stop_clock == "activity" &&
                (cfg.aging_add_stop_diffusion_k > 0.0 || !cfg.aging_add_stop_tick_scale.empty()))
            {
                error = "--aging-add-stop-clock=activity and a diffusion/tick-scale threshold clock are two aging clocks; "
                        "name one";
                return false;
            }
            if (cfg.aging_add_stop_clock == "activity" && cfg.aging_add_stop_s <= 0.0 && cfg.aging_walk_s <= 0.0 &&
                cfg.aging_taker_s <= 0.0)
            {
                error = "--aging-add-stop-clock=activity needs an aging phase to run the clock: name "
                        "--aging-add-stop-s=S>0 (or --aging-walk-s/--aging-taker-s)";
                return false;
            }
            if (budget_used || budget_params_set)
            {
                if (!budget_used)
                {
                    error = "--aging-budget-* parameters need --aging-budget-u-s=B_u>0 (0 = off)";
                    return false;
                }
                if (!(cfg.inventory_limit_override > 0) && !(cfg.target_notional_usd > 0.0) && cfg.schedule.empty())
                {
                    error = "--aging-budget-u-s needs a position cap to normalize u=|position|/risk_limit(): name "
                            "--inventory-limit>0 (or a schedule-row cap) or --target-notional-usd>0";
                    return false;
                }
                if (cfg.aging_budget_clock == "tick")
                {
                    if (!(cfg.base_spread_bps > 0.0))
                    {
                        error = "--aging-budget-clock=tick needs --quote-distance-bps>0 as its d_target";
                        return false;
                    }
                }
                else if (cfg.aging_budget_tick_scale != "linear")
                {
                    error = "--aging-budget-tick-scale only applies with --aging-budget-clock=tick";
                    return false;
                }
                if (cfg.aging_budget_taper_min > 1.0e9)
                {
                    error = "--aging-budget-taper-min is a contract count floor and must be finite and small";
                    return false;
                }
            }
            if (activity_params_set && !activity_used)
            {
                error = "--aging-activity-* parameters configure an activity clock; name --aging-budget-clock=activity "
                        "or --aging-add-stop-clock=activity";
                return false;
            }
            if (!(cfg.aging_activity_short_s > 0.0) || !(cfg.aging_activity_median_s > 0.0) ||
                cfg.aging_activity_median_s < cfg.aging_activity_short_s)
            {
                error = "--aging-activity-short-s and --aging-activity-median-s must be positive with median >= short";
                return false;
            }
            if (!(cfg.aging_activity_lo > 0.0) || !(cfg.aging_activity_hi >= cfg.aging_activity_lo))
            {
                error = "--aging-activity-lo and --aging-activity-hi must be positive with hi >= lo";
                return false;
            }
        }
        // A1 v3.1 soft-age mode (live key since ops/up-live-usd-cap; default hard = existing silence): soft replaces the
        // age>=S adding-side silence with m = clamp((1-u)^P, m_floor, 1), u = |position|/risk_limit() (normalized u
        // under --usd-cap-k), P = --clip-taper-p and m_floor = min_order_quantity/base_clip via the min-lot clamp; m=1
        // at age<S, no silence, closing side full. Soft needs both --aging-add-stop-s>0 and --clip-taper-p>0; hard is
        // the existing silence and needs nothing. The generated parser refuses an unknown mode by name; 0 on the
        // numeric keys is their off sentinel on the live path too.
        if (cfg.aging_add_stop_mode != "hard" && cfg.aging_add_stop_mode != "soft")
        {
            error = "--aging-add-stop-mode must be hard or soft";
            return false;
        }
        if (cfg.aging_add_stop_mode == "soft")
        {
            if (!(cfg.aging_add_stop_s > 0.0))
            {
                error = "--aging-add-stop-mode=soft needs --aging-add-stop-s=S>0 (the age threshold the mode acts on)";
                return false;
            }
            if (!(cfg.clip_taper_p > 0.0))
            {
                error = "--aging-add-stop-mode=soft needs --clip-taper-p=P>0 (the taper exponent (1-u)^P)";
                return false;
            }
        }
        // Attack/defence offline re-design arms (M2a/M3/M4; replay-only, default off; frozen protocol §4-§6).
        if ((cfg.clip_taper_p > 0.0 || cfg.state_taker_u_safe > 0.0 || cfg.layer_frac > 0.0) && !is_l2_family)
        {
            error = "--clip-taper-p, --state-taker-* and --layer-frac are the l2 maker's offline-re-design arms; they need l2_replay or ws";
            return false;
        }
        if (cfg.extra_layers < 1 && cfg.layer_frac > 0.0)
        {
            error = "--layer-frac splits Base's primary + extra layer; it needs --extra-layers>=1";
            return false;
        }
        if (cfg.layer_frac > 0.0 && (cfg.max_depth_ratio > 0.0 || cfg.layer_step_bps > 0.0))
        {
            error = "--layer-frac is defined on Base's two-level quote (tick-step layer); it cannot combine with --max-depth-ratio or --layer-step-bps";
            return false;
        }
        {
            const bool state_extra = cfg.state_taker_t != 600.0 || cfg.state_taker_slice_frac != 0.25 ||
                                     cfg.state_taker_walk_ticks != 5.0 || cfg.state_taker_passive_ticks != 1.0 ||
                                     cfg.state_taker_rv_mult != 1.5 || cfg.state_taker_move_ticks != 2.0 ||
                                     cfg.state_taker_move_window_s != 5.0;
            if (state_extra && cfg.state_taker_u_safe <= 0.0)
            {
                error = "--state-taker-t/slice-frac/walk-ticks/passive-ticks/rv-mult/move-ticks/move-window-s need --state-taker-u-safe";
                return false;
            }
        }
        // P1-1a closing-side give and P1-1b cancel-in-flight adds (replay-only, default off; P1-1 arms). Each is one
        // |position| hysteresis pair in contracts and refused outside l2_replay or with --live-orders, so a live seat
        // refuses it by name and the live-key schema does not carry it. On is the entry threshold; off = 0 means no
        // hysteresis (releases below on) and off must not exceed on.
        {
            const bool give_on = cfg.close_give_ct_on > 0;
            const bool give_off = cfg.close_give_ct_off > 0;
            const bool give_ticks_set = cfg.close_give_ticks != 1.0;
            if (give_off && !give_on)
            {
                error = "--close-give-ct-off needs --close-give-ct-on";
                return false;
            }
            if (give_ticks_set && !give_on)
            {
                error = "--close-give-ticks needs --close-give-ct-on";
                return false;
            }
            if (give_on && give_off && cfg.close_give_ct_off > cfg.close_give_ct_on)
            {
                error = "--close-give-ct-off must not exceed --close-give-ct-on";
                return false;
            }
            if (give_on || give_off || give_ticks_set)
            {
                if (cfg.mode != AppMode::L2Replay || cfg.live_orders)
                {
                    error = "--close-give-* is replay-only: the P1-1a closing-side give is the replay arm's, and a "
                            "live key does not carry it";
                    return false;
                }
            }
            const bool adds_on = cfg.cancel_adds_ct_on > 0;
            const bool adds_off = cfg.cancel_adds_ct_off > 0;
            if (adds_off && !adds_on)
            {
                error = "--cancel-adds-ct-off needs --cancel-adds-ct-on";
                return false;
            }
            if (adds_on && adds_off && cfg.cancel_adds_ct_off > cfg.cancel_adds_ct_on)
            {
                error = "--cancel-adds-ct-off must not exceed --cancel-adds-ct-on";
                return false;
            }
            if (adds_on || adds_off)
            {
                if (cfg.mode != AppMode::L2Replay || cfg.live_orders)
                {
                    error = "--cancel-adds-* is replay-only: the P1-1b adding-side cancel is the replay arm's, and a "
                            "live key does not carry it";
                    return false;
                }
            }
        }
        // Line-C I3 condition arms (owner round 10): replay-only, inert without --dyn-budget, and not live keys.
        {
            const bool condition_arm = cfg.dyn_budget_activate != "always" || cfg.dyn_budget_keep_skew_at_l0 ||
                                       cfg.dyn_budget_activate_inv_frac != 0.5;
            if (condition_arm)
            {
                if (!cfg.dyn_budget)
                {
                    error = "--dyn-budget-activate/--dyn-budget-activate-inv-frac/--dyn-budget-keep-skew-at-l0 "
                            "change the I3 condition and need --dyn-budget";
                    return false;
                }
                if (cfg.mode != AppMode::L2Replay || cfg.live_orders)
                {
                    error = "--dyn-budget-activate/--dyn-budget-activate-inv-frac/--dyn-budget-keep-skew-at-l0 are "
                            "replay-only: the I3 condition changes are the replay arm's, and a live key does not "
                            "carry them";
                    return false;
                }
                if (cfg.dyn_budget_activate != "inventory" && cfg.dyn_budget_activate_inv_frac != 0.5)
                {
                    error = "--dyn-budget-activate-inv-frac is the inventory gate's threshold and needs "
                            "--dyn-budget-activate=inventory";
                    return false;
                }
            }
        }
        // Owner P1 skew curve (replay-only; default linear = the recorded arithmetic).  The curve acts on the l2
        // maker's target prices, so it is refused outside l2_replay (and with live orders / recorded-leg replay), its
        // value is one of the three curves, and the shape parameters belong to their own curve.
        {
            const bool curve_arm =
                cfg.skew_curve != "linear" || cfg.skew_power != 2.0 || cfg.skew_knee_frac != 0.5;
            if (curve_arm)
            {
                if (cfg.mode != AppMode::L2Replay || cfg.live_orders)
                {
                    error = "--skew-curve/--skew-power/--skew-knee-frac change the inventory skew's shape and are "
                            "replay-only: a live key does not carry them";
                    return false;
                }
                if (cfg.skew_curve == "linear" && (cfg.skew_power != 2.0 || cfg.skew_knee_frac != 0.5))
                {
                    error = "--skew-power/--skew-knee-frac shape --skew-curve=convex|stepped and need --skew-curve";
                    return false;
                }
                if (cfg.skew_curve == "convex" && cfg.skew_knee_frac != 0.5)
                {
                    error = "--skew-knee-frac is the stepped curve's deadband and needs --skew-curve=stepped";
                    return false;
                }
                if (cfg.skew_curve == "stepped" && cfg.skew_power != 2.0)
                {
                    error = "--skew-power is the convex curve's exponent and needs --skew-curve=convex";
                    return false;
                }
            }
        }
        // Full-stack archetype glue: the owner's 2026-12-21 18:49 HKT C1_as10 directive promoted --linear-skew-off to
        // a live key (engine.linear_skew_off, 87 keys), so it is accepted on l2_replay and ws/live alike. The flag
        // zeroes only the proportional inventory shift and keeps the A-S term; no mode restriction remains.
        // Owner P1 (2026-12-20) merged rule: the two constraints on --target-notional-usd, no second size mode.
        // --own-share-cap=S_MAX is a fraction of the queue at or below 1, and it needs a target notional to cap; the
        // rolling-median window configures the cap and needs it (the default 60 is the off value and is accepted
        // silently).  The room lock is part of the cap (no separate flag).
        if (cfg.own_share_cap > 1.0)
        {
            error = "--own-share-cap is a fraction of the queue at or below 1 (0.04 = 4%)";
            return false;
        }
        if (cfg.own_share_cap > 0.0 && !(cfg.target_notional_usd > 0.0))
        {
            error = "--own-share-cap is a constraint on --target-notional-usd and needs --target-notional-usd=USD > 0";
            return false;
        }
        if (!(cfg.own_share_cap > 0.0) && cfg.q_med_window_sec != 60.0)
        {
            error = "--q-med-window-sec configures --own-share-cap and needs --own-share-cap=S_MAX";
            return false;
        }
        // Chain 1 USD-ized position cap (live key since ops/up-live-usd-cap, default off; task-7/22): --usd-cap-k=K>0
        // sets L_max,USD = K * N0 with N0 = --target-notional-usd, and derives the linked session risk envelope
        // kill_switch_loss_usd = s*K*N0 and max_exposure_usd = e*K*N0 (s=32/17.20, e=132.8/17.20, the 1x K=4 anchor).
        // It is accepted on l2_replay and ws/live; it needs N0. An explicit --inventory-limit is refused as a CLI
        // ambiguity (the live reader omits it when usd_cap_k>0; the schedule-row cap is overridden by L0_ct(P)). The
        // linked limits may be named explicitly (a live profile carries both): they are accepted only when equal to
        // s*K*N0 / e*K*N0 within 0.01 and refused otherwise naming both values; absent, they are derived. The multiplier
        // overrides --usd-cap-stop-mult/--usd-cap-exposure-mult are replay-only and need K>0.
        {
            // Live keys since research/up-live-keys: the per-profile s/e (defaults 1.860465/7.720930 = 32/17.20,
            // 132.8/17.20) are the linked envelope's ratios; named without --usd-cap-k they have nothing to size.
            const bool usd_mult_set = std::abs(cfg.usd_cap_stop_mult - iteration::kUsdCapStopMult) > 1e-12 ||
                                      std::abs(cfg.usd_cap_exposure_mult - iteration::kUsdCapExposureMult) > 1e-12;
            if (usd_mult_set && !(cfg.usd_cap_k > 0.0))
            {
                error = "--usd-cap-stop-mult/--usd-cap-exposure-mult configure --usd-cap-k and need --usd-cap-k=K>0";
                return false;
            }
            if (cfg.usd_cap_k > 0.0)
            {
                if (!(cfg.usd_cap_stop_mult > 0.0) || !(cfg.usd_cap_exposure_mult > 0.0))
                {
                    error = "--usd-cap-stop-mult and --usd-cap-exposure-mult must be positive: the linked envelope is "
                            "kill_switch_loss_usd = s*K*N0 and max_exposure_usd = e*K*N0";
                    return false;
                }
                if (!is_l2_family)
                {
                    error = "--usd-cap-k is the l2 maker's USD-ized position cap; it needs l2_replay or ws";
                    return false;
                }
                if (!(cfg.target_notional_usd > 0.0))
                {
                    error = "--usd-cap-k needs --target-notional-usd=USD>0 as N0 (L_max,USD = K * N0)";
                    return false;
                }
                if (cfg.inventory_limit_override > 0)
                {
                    error = "--usd-cap-k and --inventory-limit are two position caps; name one (the live reader omits "
                            "--inventory-limit when usd_cap_k>0, and the schedule-row cap is overridden by L0_ct(P))";
                    return false;
                }
                const double l_max_usd = iteration::usd_cap_l_max_usd(cfg.usd_cap_k, cfg.target_notional_usd);
                const double want_stop = iteration::usd_cap_linked_loss_usd(l_max_usd, cfg.usd_cap_stop_mult);
                const double want_cap = iteration::usd_cap_linked_exposure_usd(l_max_usd, cfg.usd_cap_exposure_mult);
                auto number_text = [](double value) {
                    std::ostringstream text;
                    text << value;
                    return text.str();
                };
                auto ratio_text = [](double value) {
                    std::ostringstream text;
                    text << std::fixed << std::setprecision(6) << value;
                    return text.str();
                };
                if (cfg.kill_switch_loss_usd > 0.0)
                {
                    if (std::abs(cfg.kill_switch_loss_usd - want_stop) > 0.01)
                    {
                        error = "--usd-cap-k derives kill_switch_loss_usd = s*K*N0 = " + number_text(want_stop) +
                                " (K=" + number_text(cfg.usd_cap_k) + ", N0=" + number_text(cfg.target_notional_usd) +
                                ", s=" + ratio_text(cfg.usd_cap_stop_mult) + "); --kill-switch-loss-usd=" +
                                number_text(cfg.kill_switch_loss_usd) +
                                " disagrees (must match within 0.01)";
                        return false;
                    }
                }
                else
                    cfg.kill_switch_loss_usd = want_stop;
                if (cfg.max_exposure_usd > 0.0)
                {
                    if (std::abs(cfg.max_exposure_usd - want_cap) > 0.01)
                    {
                        error = "--usd-cap-k derives max_exposure_usd = e*K*N0 = " + number_text(want_cap) +
                                " (K=" + number_text(cfg.usd_cap_k) + ", N0=" + number_text(cfg.target_notional_usd) +
                                ", e=" + ratio_text(cfg.usd_cap_exposure_mult) + "); --max-exposure-usd=" +
                                number_text(cfg.max_exposure_usd) +
                                " disagrees (must match within 0.01)";
                        return false;
                    }
                }
                else
                    cfg.max_exposure_usd = want_cap;
            }
        }
        if (!cfg.paper_broker &&
            (cfg.broker_reject_every > 0 || cfg.broker_partial_every > 0 || cfg.broker_drop_every > 0 ||
             cfg.broker_outage_after > 0 || cfg.broker_outage_holds > 0))
        {
            // Silently ignoring a fault would make a faulted run and a clean run indistinguishable in
            // the summary, which is the one thing a fault injection must never do.
            error = "a --broker-* fault needs --paper-broker, the broker it is a fault of";
            return false;
        }
        if (cfg.broker_outage_holds > 0 && cfg.broker_outage_after == 0)
        {
            error = "--broker-outage-holds needs --broker-outage-after: nothing says when the venue goes";
            return false;
        }
        if (!cfg.order_gateway &&
            (cfg.gateway_ack_timeout_us > 0 || cfg.gateway_retry_on_timeout))
        {
            // The same reason as the broker faults: a knob that configures a layer the run does not
            // build would leave a timed-out run and a clean one indistinguishable in the summary.
            error = "a --gateway-* flag needs --order-gateway, the gateway it configures";
            return false;
        }
        if (cfg.gateway_retry_on_timeout && cfg.gateway_ack_timeout_us == 0)
        {
            error = "--gateway-retry-timeouts needs --gateway-ack-timeout-us: nothing says when to retry";
            return false;
        }
        if (cfg.markout_cover && cfg.strategy_name != "active_l2" &&
            cfg.strategy_name != "adaptive_l2")
        {
            error = "--markout-cover needs a strategy whose decision layer carries the gate: active_l2 or "
                    "its adaptive_l2 alias";
            return false;
        }
        // D3: the legacy inventory shift was accepted by every L2 strategy but only inventory_aware_l2 reads it; on
        // active_l2/adaptive_l2 it was a silent no-op. Refuse it there rather than let a run believe it moved the quote.
        if (cfg.inventory_shift_ticks > 0.0 && cfg.strategy_name != "inventory_aware_l2")
        {
            error = "--inventory-shift-ticks is the legacy inventory_aware_l2 quote shift: this strategy ignores it, "
                    "so name --strategy inventory_aware_l2 or remove the flag";
            return false;
        }
        // The two state switches added 2026-11-26. Both configure a maker's own decision layer, so naming them on a
        // strategy that does not read them would leave two runs that differ only in a flag indistinguishable.
        const bool maker_with_state = cfg.strategy_name == "active_l2" ||
                                      cfg.strategy_name == "adaptive_l2" ||
                                      cfg.strategy_name == "inventory_aware_l2";
        if (cfg.amend_on_toxicity && !maker_with_state)
        {
            error = "--amend-on-toxicity needs a maker whose decision layer carries the state: active_l2, its "
                    "adaptive_l2 alias, or inventory_aware_l2";
            return false;
        }
        if (cfg.toxicity_imbalance > 0.0 && !cfg.amend_on_toxicity)
        {
            error = "--toxicity-imbalance is the threshold of --amend-on-toxicity, which this run does not ask for";
            return false;
        }
        if (cfg.signal_mode != "flow" && cfg.strategy_name != "active_l2" &&
            cfg.strategy_name != "adaptive_l2")
        {
            error = "--signal-mode is the active_l2 strategy's reference price: it needs --strategy active_l2";
            return false;
        }
        if (cfg.depth_shift_bps > 0.0 && cfg.strategy_name != "active_l2" &&
            cfg.strategy_name != "adaptive_l2")
        {
            error = "--depth-shift-bps is the active_l2 depth signal's shift: it needs --strategy active_l2";
            return false;
        }
        if ((cfg.inventory_tier_frac > 0.0 || cfg.inventory_tier_bps > 0.0) &&
            cfg.strategy_name != "active_l2" && cfg.strategy_name != "adaptive_l2")
        {
            error = "--inventory-tier-frac/--inventory-tier-bps are the active_l2 inventory tier: it needs "
                    "--strategy active_l2";
            return false;
        }
        if (cfg.inventory_tier_frac > 0.0 && cfg.inventory_tier_bps <= 0.0)
        {
            error = "--inventory-tier-frac needs --inventory-tier-bps above zero";
            return false;
        }
        // The generated parse writes the enum's string from the schema; the allowed values are checked here so a
        // misspelt mode is refused instead of silently leaving the factory on its flow default (measured 2026-12-06:
        // `--signal-mode=bad` exited 0 before this check).
        if (cfg.signal_mode != "baseline" && cfg.signal_mode != "depth" && cfg.signal_mode != "micro" &&
            cfg.signal_mode != "flow" && cfg.signal_mode != "depth_noguard")
        {
            error = "--signal-mode is baseline, depth, micro, flow or depth_noguard";
            return false;
        }
        if ((!cfg.flow_guard || cfg.trade_window > 0 || cfg.toxicity_flow_threshold > 0.0) &&
            cfg.strategy_name != "active_l2" && cfg.strategy_name != "adaptive_l2")
        {
            error = "--flow-guard / --trade-window / --toxicity-flow-threshold are the active_l2 guards: they need "
                    "--strategy active_l2";
            return false;
        }
        if (cfg.single_sided_enter > 0 && cfg.single_sided_exit > cfg.single_sided_enter)
        {
            error = "--single-sided-exit must not exceed --single-sided-enter (the band would re-arm itself)";
            return false;
        }
        if (cfg.hawkes_hold_ms > 0 && cfg.hawkes_ratio <= 0)
        {
            error = "--hawkes-hold-ms needs --hawkes-ratio (the arm it holds)";
            return false;
        }
        if (cfg.hawkes_move_bps > 0 && cfg.hawkes_ratio <= 0)
        {
            error = "--hawkes-move-bps needs --hawkes-ratio (the arm it conditions)";
            return false;
        }
        if (cfg.hawkes_ratio > 0 && cfg.hawkes_tau_ms <= 0)
        {
            error = "--hawkes-ratio needs --hawkes-tau-ms (the decay the share is measured over)";
            return false;
        }
        if (!cfg.volume_skew.empty() && cfg.strategy_name != "active_l2")
        {
            error = "--volume-skew is the active_l2 inventory-scaled clip: it needs --strategy active_l2";
            return false;
        }
        if (cfg.ml_toxicity_quantile > 0 && cfg.strategy_name != "active_l2")
        {
            error = "--ml-toxicity-quantile is the active_l2 toxicity gate: it needs --strategy active_l2";
            return false;
        }
        if ((cfg.hawkes_ratio > 0 || cfg.hawkes_tau_ms > 0) && cfg.strategy_name != "active_l2" &&
            cfg.strategy_name != "adaptive_l2")
        {
            error = "--hawkes-tau-ms/--hawkes-ratio are the active_l2 flow nowcast: they need --strategy active_l2";
            return false;
        }
        if (cfg.obi_adverse_ticks != 1.0 && cfg.obi_adverse_threshold <= 0.0)
        {
            error = "--obi-adverse-ticks is the widening of an armed hysteresis: it needs --obi-adverse-threshold";
            return false;
        }
        if (cfg.obi_adverse_threshold > 0.0 && cfg.strategy_name != "active_l2" &&
            cfg.strategy_name != "adaptive_l2")
        {
            error = "--obi-adverse-threshold is the active_l2 quote placement: it needs --strategy active_l2";
            return false;
        }
        if (cfg.obi_cancel_threshold > 0.0 && cfg.strategy_name != "active_l2" &&
            cfg.strategy_name != "adaptive_l2")
        {
            error = "--obi-cancel-threshold is the active_l2 touch-imbalance guard: it needs --strategy active_l2";
            return false;
        }
        // V2 Module 2 generic DAS validation (replay-only): everything else about the module is inert unless the
        // two fractions are set; a run that names any non-default DAS field must arm both and stay on active_l2's
        // I1/P1 USD-cap path.  --v2-das-levels alone does not arm it (used for the default-off parity check).
        if (cfg.v2_das_target_frac > 0.0 || cfg.v2_das_lmax_frac > 0.0 ||
            cfg.v2_das_target_floor_usd != 0.75 || cfg.v2_das_target_cap_usd != 4.30 ||
            cfg.v2_das_lmax_floor_usd != 6.0 || cfg.v2_das_lmax_cap_usd != 60.0 ||
            cfg.v2_das_turnover_window_s != 300 || cfg.v2_das_turnover_ref != 1.0 ||
            cfg.v2_das_turnover_exp != 0.5 || cfg.v2_das_turnover_floor != 0.5 || cfg.v2_das_turnover_cap != 1.0 ||
            cfg.v2_das_h2 || cfg.v2_das_h2b || cfg.v2_das_h2b_floor_frac != 0.0 || cfg.v2_das_h2b_drop_cap_frac != 0.0 ||
            cfg.v2_das_depth_window_s != 60 || cfg.v2_das_depth_min_samples != 20 ||
            cfg.v2_das_lmax_rate_up_per_s != 0.05 || cfg.v2_das_lmax_rate_down_per_s != 0.01 ||
            cfg.v2_das_exposure_headroom_frac != 0.20)
        {
            if (!(cfg.v2_das_target_frac > 0.0 && cfg.v2_das_lmax_frac > 0.0))
            {
                error = "--v2-das-target-frac and --v2-das-lmax-frac must both be set to arm generic DAS";
                return false;
            }
            if (cfg.v2_das_h2b)
            {
                if (!cfg.v2_das_h2)
                {
                    error = "--v2-das-h2b is the H2b mode: it needs --v2-das-h2=1 as well";
                    return false;
                }
                if (!(cfg.usd_cap_k > 0.0))
                {
                    error = "--v2-das-h2b target = L_max_eff / K: it needs --usd-cap-k > 0 (the seat target/L_max anchor)";
                    return false;
                }
                if (!(cfg.v2_das_lmax_frac > 0.0))
                {
                    error = "--v2-das-h2b needs --v2-das-lmax-frac > 0 (the depth fraction; H2b arms use 0.07)";
                    return false;
                }
            }
            if ((cfg.v2_das_h2b_floor_frac > 0.0 || cfg.v2_das_h2b_drop_cap_frac > 0.0) && !cfg.v2_das_h2b)
            {
                error = "--v2-das-h2b-floor-frac / --v2-das-h2b-drop-cap-frac are H2c flags: they need --v2-das-h2b=1";
                return false;
            }
            if (cfg.v2_das_h2)
            {
                // H2 reads the seat exposure ceiling (--max-exposure-usd) and the seat target/K anchor; the fixed
                // target/L_max USD tiers belong to legacy DAS only and are refused in H2 to keep H2 dimensionless.
                if (!(cfg.max_exposure_usd > 0.0))
                {
                    error = "--v2-das-h2 binds clip and L_max to the remaining --max-exposure-usd room: name "
                            "--max-exposure-usd > 0";
                    return false;
                }
                if (!(cfg.v2_das_target_floor_usd == 0.75 && cfg.v2_das_target_cap_usd == 4.30 &&
                      cfg.v2_das_lmax_floor_usd == 6.0 && cfg.v2_das_lmax_cap_usd == 60.0))
                {
                    error = "--v2-das-h2 is dimensionless: the legacy --v2-das-*-usd floors/caps are not used in H2";
                    return false;
                }
                if (!(cfg.target_notional_usd > 0.0) || !(cfg.usd_cap_k > 0.0))
                {
                    error = "--v2-das-h2 reads the I1/P1 USD-cap path: it needs --target-notional-usd and --usd-cap-k";
                    return false;
                }
            }
            if (!(cfg.v2_das_target_cap_usd >= cfg.v2_das_target_floor_usd) ||
                !(cfg.v2_das_lmax_cap_usd >= cfg.v2_das_lmax_floor_usd))
            {
                error = "--v2-das floors must not exceed their caps (target and lmax)";
                return false;
            }
            if (!(cfg.v2_das_turnover_floor <= cfg.v2_das_turnover_cap))
            {
                error = "--v2-das-turnover-floor must not exceed --v2-das-turnover-cap";
                return false;
            }
            if (!(cfg.target_notional_usd > 0.0) || !(cfg.usd_cap_k > 0.0))
            {
                error = "--v2-das-* reads the I1/P1 USD-cap path: it needs --target-notional-usd and --usd-cap-k";
                return false;
            }
            if (cfg.strategy_name != "active_l2" && cfg.strategy_name != "adaptive_l2")
            {
                error = "--v2-das-* is the active_l2 quote-size path: it needs --strategy active_l2";
                return false;
            }
        }
        if ((cfg.single_sided_enter > 0 || cfg.single_sided_exit > 0) && cfg.strategy_name != "active_l2" &&
            cfg.strategy_name != "adaptive_l2")
        {
            error = "--single-sided-enter/--single-sided-exit are the active_l2 flow bias: they need --strategy active_l2";
            return false;
        }
        if ((cfg.wall_gate_ms > 0 || cfg.wall_gate_binary || cfg.wall_gate_norm_raw) &&
            cfg.strategy_name != "active_l2" &&
            cfg.strategy_name != "adaptive_l2")
        {
            error = "--wall-gate-ms / --wall-gate-binary are the active_l2 depth gate: they need --strategy active_l2";
            return false;
        }
        if (cfg.wind_down_skew_minutes > 0 && cfg.wind_down_end_minute <= 0.0)
        {
            error = "--wind-down-skew-minutes needs --wind-down-end=HH:MM: the strategy cannot see when the session "
                    "ends, so the clock it counts back from has to be named";
            return false;
        }
        // D2: the A-S time-decay term is proportional to a clock. Steady sets tau=1; the finite form needs both a
        // session start and a later wind-down end (00:00 is a real start, -1 is unset). A bps value or a non-zero
        // schedule-row skew named without either would be a silent no-op, so it is refused by name.
        const auto as_skew_clock_valid = [&]()
        {
            return cfg.as_skew_steady ||
                   (cfg.session_start_minute >= 0.0 && cfg.wind_down_end_minute > 0.0 &&
                    cfg.wind_down_end_minute > cfg.session_start_minute);
        };
        bool schedule_has_skew = false;
        if (!cfg.schedule.empty())
        {
            std::vector<ScheduleRow> rows;
            if (!parse_schedule(cfg.schedule, rows, error))
            {
                return false;
            }
            // The session applies the table at every view (`L2Session::apply_regime`), so a schedule is a real
            // regime switch, not a flag a run would ignore. A row's sixth field is the A-S skew in bps; it needs a
            // clock, or the row's skew would join --as-skew-bps in being a silent no-op (D2).
            for (const auto& row : rows)
            {
                if (row.skew_bps > 0.0)
                {
                    schedule_has_skew = true;
                    if (!as_skew_clock_valid())
                    {
                        error = "--schedule row skew > 0 activates the A-S time-decay skew and needs a clock: "
                                "--as-skew-steady (a 24/7 seat) or --session-start=HH:MM with a later --wind-down-end=HH:MM; "
                                "0 on every row leaves the proportional inventory skew unchanged";
                        return false;
                    }
                }
            }
        }
        if (cfg.as_skew_ticks > 0.0)
        {
            if (cfg.as_skew_bps > 0.0)
            {
                error = "--as-skew-bps and --as-skew-ticks are one A-S skew in two rulers; name one";
                return false;
            }
            if (!as_skew_clock_valid())
            {
                error = "--as-skew-ticks activates the A-S time-decay skew and needs a clock: --as-skew-steady (constant "
                        "tau) or --session-start=HH:MM with --wind-down-end=HH:MM later than the start";
                return false;
            }
        }
        if (cfg.as_skew_bps > 0.0 && !as_skew_clock_valid())
        {
            error = "--as-skew-bps activates the A-S time-decay skew and needs a clock: --as-skew-steady (constant tau) "
                    "or --session-start=HH:MM with --wind-down-end=HH:MM later than the start (the finite-session form); "
                    "without either the term would be a silent no-op (name a clock, or set the skew to 0 for none)";
            return false;
        }
                if (cfg.wind_down_end_minute > 0.0 && cfg.wind_down_skew_minutes == 0 && cfg.as_skew_bps == 0.0 &&
            !schedule_has_skew)
        {
            error = "--wind-down-end names when a wind-down ends and --wind-down-skew-minutes says how long it runs; "
                    "name both (or name --as-skew-bps, which reads the same clock for the time-decaying skew and needs no "
                    "wind-down to be running)";
            return false;
        }
        if (cfg.wind_down_skew_minutes > 0 && !maker_with_state)
        {
            error = "--wind-down-skew-minutes is the maker's own inventory skew: it needs active_l2, adaptive_l2 or "
                    "inventory_aware_l2";
            return false;
        }
        if (cfg.wind_down_adverse_bps > 0.0 && cfg.wind_down_skew_minutes == 0)
        {
            error = "--wind-down-adverse-bps is the condition on a wind-down and needs --wind-down-skew-minutes with "
                    "--wind-down-end; on its own it configures nothing";
            return false;
        }
        // D1: --reduce-only-exit is the wind-down's taker leg and needs the wind-down's own clock (end + minutes).
        // NES's profile carries reduce_only_exit: true with no wind_down keys; its current live behaviour is the inert
        // quoting both sides quote, and the hard rule is that the next release does not change NES silently. So this
        // is a visible, non-behavioural warning rather than a refusal or an activation; the partial wind-down forms
        // (end alone, minutes alone) are already refused above by name, and a run with an explicit clock activates the
        // existing reduce-only exit path.
        if (cfg.reduce_only_exit && !(cfg.wind_down_skew_minutes > 0 && cfg.wind_down_end_minute > 0.0))
        {
            cfg.warnings.push_back(
                "--reduce-only-exit is set without a wind-down clock (--wind-down-end and --wind-down-skew-minutes); "
                "the reduce-only wind-down exit is inert and the run keeps NES's existing quoting behaviour");
        }
        if (cfg.max_depth_ratio > 0.0 && !maker_with_state)
        {
            error = "--max-depth-ratio sizes a quote to the book the maker is quoting: it needs active_l2, adaptive_l2 "
                    "or inventory_aware_l2";
            return false;
        }
        if (cfg.max_depth_ratio > 0.0 && cfg.extra_layers > 0)
        {
            error = "--extra-layers and --max-depth-ratio both build a ladder -- one at a fixed step, one at a size the "
                    "book can absorb; name one";
            return false;
        }
        // D5: depth_ladder_max now defaults to the engine's own 4 rungs (aligned with the schema), so only an
        // *explicit* flag without --max-depth-ratio is the incomplete-ladder refusal; an omitted flag is the engine's
        // unchanged default and every recorded run keeps its 4-rung ceiling.
        if (cfg.depth_ladder_max_set && cfg.depth_ladder_max > 0 && cfg.max_depth_ratio <= 0.0)
        {
            error = "--depth-ladder-max sets how many rungs the depth cap builds and needs --max-depth-ratio";
            return false;
        }
        if (cfg.trend_signal_burst && cfg.strategy_name != "trend_l2")
        {
            error = "--trend-signal=burst is the trend line's signal: it needs --strategy trend_l2";
            return false;
        }
        if (!cfg.trend_signal_burst &&
            (cfg.trend_burst_ticks > 0.0 || cfg.trend_burst_window_ms > 0 || cfg.trend_burst_obi > 0.0 ||
             cfg.trend_burst_hold_views > 0))
        {
            error = "--trend-burst configures --trend-signal=burst, which this run does not ask for";
            return false;
        }
    }
    else if (cfg.mode == AppMode::Carry)
    {
        // Two funding histories and the position they are measured with. There is no book file and no
        // strategy, so every other input is a flag and this branch owns all of them.
        if (argc < 4)
        {
            error = "carry requires two funding rate files";
            return false;
        }
        cfg.path_or_port = argv[2];
        cfg.funding_b_path = argv[3];
        for (int argument = 4; argument < argc; ++argument)
        {
            const std::string flag = argv[argument];
            if (flag.compare(0, kSymbolAPrefix.size(), kSymbolAPrefix) == 0)
                cfg.symbol = flag.substr(kSymbolAPrefix.size());
            else if (flag.compare(0, kSymbolBPrefix.size(), kSymbolBPrefix) == 0)
                cfg.symbol_b = flag.substr(kSymbolBPrefix.size());
            else if (flag.compare(0, kNotionalPrefix.size(), kNotionalPrefix) == 0)
            {
                std::istringstream stream(flag.substr(kNotionalPrefix.size()));
                if (!(stream >> cfg.carry_notional_usd) || !(cfg.carry_notional_usd > 0.0))
                {
                    error = "--notional-usd must be a positive number";
                    return false;
                }
            }
            else if (flag.compare(0, kLongPrefix.size(), kLongPrefix) == 0)
            {
                const std::string leg = flag.substr(kLongPrefix.size());
                if (leg == "a")
                    cfg.carry_leg_a_long = true;
                else if (leg == "b")
                    cfg.carry_leg_a_long = false;
                else
                {
                    error = "--long must be a or b";
                    return false;
                }
            }
            else
            {
                error = "carry flags must be --symbol-a=SYM, --symbol-b=SYM, --notional-usd=N, or "
                        "--long=a|b";
                return false;
            }
        }
        if (cfg.symbol.empty() || cfg.symbol_b.empty())
        {
            error = "carry needs --symbol-a and --symbol-b, because the venue's fee schedule is looked up "
                    "by symbol and not passed on the command line";
            return false;
        }
        if (cfg.symbol == cfg.symbol_b)
        {
            error = "carry needs two different symbols: the same one on both legs would net into a single "
                    "position rather than a hedge";
            return false;
        }
        for (const std::string& path : {cfg.path_or_port, cfg.funding_b_path})
        {
            if (!std::filesystem::is_regular_file(to_abs_path(path)))
            {
                error = "carry funding file does not exist: " + to_abs_path(path);
                return false;
            }
        }
        return true;
    }
    else if (argc > 5 || (cfg.mode == AppMode::LegacyUdp && argc > 4))
    {
        error = "too many arguments";
        return false;
    }

    const bool is_replay_mode =
        cfg.mode == AppMode::Replay || cfg.mode == AppMode::L2Replay ||
        cfg.mode == AppMode::WebSocket;
    if (!is_replay_mode && argc >= 3) cfg.path_or_port = argv[2];
    if (cfg.mode == AppMode::LegacyCsv && cfg.path_or_port.empty())
    {
        error = "CSV path cannot be empty";
        return false;
    }
    if (cfg.mode == AppMode::LegacyCsv &&
        !std::filesystem::is_regular_file(to_abs_path(cfg.path_or_port)))
    {
        error = "CSV file does not exist: " + to_abs_path(cfg.path_or_port);
        return false;
    }

    if (!is_replay_mode && argc >= 4)
    {
        if (cfg.mode == AppMode::LegacyUdp)
        {
            cfg.strategy_name = argv[3];
        }
        else if (!parse_integer(argv[3], cfg.delay) || cfg.delay < 0)
        {
            error = "delay must be a non-negative integer";
            return false;
        }
    }
    if (!is_replay_mode && argc >= 5) cfg.strategy_name = argv[4];

    // One list, searched rather than spelled out: the names this accepts and the names the usage text
    // prints are the same array, so they cannot drift apart again.
    const std::string_view requested_strategy = cfg.strategy_name;
    if (std::find(kStrategyNames.begin(), kStrategyNames.end(), requested_strategy) ==
        kStrategyNames.end())
    {
        error = "unsupported strategy name";
        return false;
    }

    if (cfg.mode == AppMode::LegacyUdp)
    {
        int port = 0;
        if (!parse_integer(cfg.path_or_port, port) || port < 1 || port > 65535)
        {
            error = "UDP port must be an integer from 1 to 65535";
            return false;
        }
    }

    return true;
}
