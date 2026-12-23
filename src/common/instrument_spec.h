#pragma once

#include <cstdint>
#include <string>
#include <string_view>

struct InstrumentSpec
{
    std::string exchange;
    std::string symbol;
    double tick_size{0.00001};
    uint64_t quantity_scale{1};
    // USD value of one quantity unit, for instruments where that value does not come from the
    // traded price. 0 means "the traded price is the unit value", which is correct for an
    // instrument quoted in quote currency per unit: one BTCUSDT unit is one BTC and is worth
    // exactly `price` USD.
    //
    // Deribit perpetual contracts are quoted in USD per contract, but one contract has a fixed
    // USD face value of 10. A BTC-PERPETUAL contract is therefore worth 10 USD and not the BTC
    // price, so it sets 10 here. Getting this wrong scales every fee and every cash balance by
    // the price, which is roughly 630x at 2020 BTC prices.
    double unit_notional_usd{0.0};
    // USD value of one price unit in one quantity unit: the contract multiplier of a listed future. One micro
    // E-mini S&P 500 contract is 5 USD per index point, so a unit that is one contract is worth `price * 5` and
    // a quarter point tick is 1.25 USD rather than 0.25. 1, the default, leaves the unit value as the traded
    // price, which is every instrument this repository traded before the futures entry; multiplying by it is
    // exact, so no schedule that existed before moves.
    double multiplier{1.0};
    uint64_t lot_size{1};
    uint64_t min_order_quantity{1};
    // Base asset amount in one quantity unit of the feed, for an instrument quoted in contracts. One OKX
    // BTC-USDT-SWAP contract is 0.01 BTC, so a size of 250 in the file is 2.5 BTC. An instrument whose
    // size is already a base amount leaves this at 1.
    double contract_size{1.0};
    double maker_fee_rate{0.0};
    double taker_fee_rate{0.0};
    // Commission charged for each unit of the instrument, on top of the rates above, in USD. A rate cannot
    // express the cost of a US equity fill: five tenths of a cent a share is 0.5 basis points at a 100 dollar
    // share price and 5 basis points at a 10 dollar one, so the cost of a fill depends on the share price in a
    // way a fraction of notional cannot represent. Every instrument this repository traded before the equity
    // entry leaves it at zero, which is what makes the field additive rather than a change to those schedules.
    double fee_per_share{0.0};
    // The rest of a share schedule, all zero by default so that an instrument which does not set them is
    // priced exactly as it was before they existed. A broker's equity schedule has four more terms than a
    // rate and a per-share commission: a **floor under the commission of one order**, charged once per order
    // instance rather than once per fill; a **fee on the proceeds of a sale**; **per-share fees on every
    // execution** (clearing and the consolidated audit trail); and the venue's **credit when a fill adds
    // liquidity**, which is a payment rather than a cost and is why a market maker's schedule is read in
    // full rather than as a commission. Read from a broker's own pages on 2026-10-02 -- 0.0000206 of
    // aggregate sales, 0.0002 and 0.000003 a share, and 0.0013 a share of credit for displayed add liquidity
    // on the venue this repository measured -- and left at zero here, because the rates belong to an account
    // and the account's first trade confirmation is what should set them.
    double min_commission_per_order{0.0};
    double regulatory_fee_rate{0.0};
    double clearing_fee_per_share{0.0};
    double audit_fee_per_share{0.0};
    double maker_rebate_per_share{0.0};
};

// The coin a quantity of this instrument is of: the first field of a name whose convention is `COIN-QUOTE-TYPE`
// (`BTC-USDT-SWAP`, `BTC-PERPETUAL`), and the whole name when it carries no separator (`BTCUSDT`, `SPY`).
//
// It exists because a position is a quantity of one coin, and the two processes that compare one -- the engine with
// its ledger and the relay with the venue -- know the instrument by different names. Saying which coin the units are
// of is what makes the comparison checkable: `BTC-PERPETUAL` and `BTC-USDT-SWAP` are one quantity of BTC, and a run
// publishing one against a venue holding the other is not a break but a number about nothing. The rule is here rather
// than in either process so the two cannot split a name differently.
inline std::string base_coin_of(std::string_view symbol)
{
    const auto separator = symbol.find('-');
    return std::string(separator == std::string_view::npos ? symbol : symbol.substr(0, separator));
}

// USD value of one quantity unit at `price`. Shared by the fee model and the portfolio so the
// two cannot disagree about what a filled quantity is worth.
inline double unit_notional_at(double unit_notional_usd, double multiplier, double price)
{
    return unit_notional_usd > 0.0 ? unit_notional_usd : price * multiplier;
}

// USD value of `quantity` units held from `entry_price` to `price`. With a price based unit this
// is quantity * price. With a fixed USD face value the position holds a fixed USD exposure whose
// base amount was acquired at the entry price, which is the inverse contract relationship, so
// its value scales with the price ratio.
inline double position_value(double unit_notional_usd, double multiplier, double quantity,
                             double entry_price, double price)
{
    if (entry_price <= 0.0) return 0.0;
    return unit_notional_at(unit_notional_usd, multiplier, entry_price) * quantity *
           (price / entry_price);
}

// USD value of a fill of `quantity` units at `price`: what a venue charges its rate on, and what a carry's
// funding is measured against. With a price based unit it is `price * quantity`; with a fixed USD face value
// it is the face value times the number of contracts.
inline double fill_notional_usd(double unit_notional_usd, double multiplier, double price,
                                uint64_t quantity, uint64_t quantity_scale)
{
    const double units = quantity_scale > 0
                             ? static_cast<double>(quantity) / static_cast<double>(quantity_scale)
                             : static_cast<double>(quantity);
    return unit_notional_at(unit_notional_usd, multiplier, price) * units;
}

// USD fee a venue charges for filling `quantity` units at `price`: the USD value of the fill times `rate`,
// plus `fee_per_share` for each unit. The two terms are added rather than chosen between, because a venue can
// charge both and because a per-share commission is what a US equity fill actually costs. Shared by the
// matching engine and by a caller that books a fill outside a book, so the two cannot disagree about what a
// fill costs, exactly as unit_notional_at is shared by the fee model and the portfolio.
inline double fee_on_fill(double rate, double unit_notional_usd, double multiplier, double fee_per_share,
                          double price, uint64_t quantity, uint64_t quantity_scale)
{
    const double units = quantity_scale > 0
                             ? static_cast<double>(quantity) / static_cast<double>(quantity_scale)
                             : static_cast<double>(quantity);
    return fill_notional_usd(unit_notional_usd, multiplier, price, quantity, quantity_scale) * rate +
           units * fee_per_share;
}

// The part of a fill's fee that is neither a rate nor a per-unit commission: the fees a share schedule
// charges on the proceeds of a sale and on every execution, minus the venue's credit when the fill makes the
// book deeper. It is a second function rather than four more parameters on fee_on_fill because it needs two
// facts fee_on_fill does not: which side of the trade the fill is, and whether it added or removed liquidity.
//
// It is templated on the schedule type because the matching engine's FeeSchedule and an InstrumentSpec carry
// these fields under the same names, and one arithmetic shared by both is what keeps them from drifting apart.
template <typename Schedule>
inline double schedule_fee_on_fill(const Schedule& schedule, double price, uint64_t quantity, bool sell,
                                   bool added_liquidity)
{
    const double units = schedule.quantity_scale > 0
                             ? static_cast<double>(quantity) /
                                   static_cast<double>(schedule.quantity_scale)
                             : static_cast<double>(quantity);
    double fee = units * (schedule.clearing_fee_per_share + schedule.audit_fee_per_share);
    if (sell)
        fee += fill_notional_usd(schedule.unit_notional_usd, schedule.multiplier, price, quantity,
                                 schedule.quantity_scale) *
               schedule.regulatory_fee_rate;
    if (added_liquidity) fee -= units * schedule.maker_rebate_per_share;
    return fee;
}

// What a floor under one order's commission still owes, given what that order's fills have been charged so
// far. It takes the charged amount rather than the order's quantity because a broker charges the floor per
// order instance and not per fill, so the shortfall is only known when the order ends: a 100 share order that
// fills 26 shares and is replaced has been charged for 26 shares and owes the rest of the floor.
inline double min_commission_shortfall(double min_commission_per_order, double commission_charged)
{
    return min_commission_per_order > commission_charged ? min_commission_per_order - commission_charged
                                                         : 0.0;
}

// A USD-M perpetual on Binance, which is one factory rather than one function per symbol because every symbol
// on the venue shares the fee schedule and differs only in its tick and its lot step. That difference is the
// point: this venue's tick runs from ten cents on BTCUSDT to a hundredth of a millicent on DOGEUSDT, which is a
// factor of ten thousand, so it is where the tick curve is drawn. Price-quoted, so a unit is worth its price;
// one quantity unit is one step of the venue's lot size, which makes `quantity_scale` the reciprocal of the step.
inline InstrumentSpec binance_usdt_swap_spec(const std::string& symbol, double tick_size,
                                             uint64_t quantity_scale)
{
    return InstrumentSpec{.exchange = "binance",
                          .symbol = symbol,
                          .tick_size = tick_size,
                          .quantity_scale = quantity_scale,
                          .unit_notional_usd = 0.0,
                          .lot_size = 1,
                          .min_order_quantity = 1,
                          .maker_fee_rate = 0.0002,
                          .taker_fee_rate = 0.0004};
}

inline InstrumentSpec btc_usdt_spec(uint64_t quantity_scale = 1000000)
{
    return binance_usdt_swap_spec("BTCUSDT", 0.10, quantity_scale);
}

// Two more points on the tick curve, chosen for the ratio rather than for the volume: XRPUSDT quotes a
// hundredth of a cent against a price near sixty cents, which is 1.6 bps of tick -- twice the coarsest
// instrument measured so far -- and DOGEUSDT quotes a hundredth of a millicent against twenty cents, 0.5 bps.
// Both take the venue's own lot step as the unit (0.1 XRP and 1 DOGE), so the scale is 10 and 1 rather than
// the million that suits a fraction of a coin. The venue's minimum notional of five dollars is not modelled.
inline InstrumentSpec xrp_usdt_swap_spec()
{
    return binance_usdt_swap_spec("XRPUSDT", 0.0001, 10);
}

inline InstrumentSpec doge_usdt_swap_spec()
{
    return binance_usdt_swap_spec("DOGEUSDT", 0.00001, 1);
}

inline InstrumentSpec deribit_btc_perpetual_spec()
{
    return InstrumentSpec{.exchange = "deribit",
                          .symbol = "BTC-PERPETUAL",
                          .tick_size = 0.5,
                          .quantity_scale = 1,
                          // One Deribit BTC-PERPETUAL contract is worth a fixed 10 USD.
                          .unit_notional_usd = 10.0,
                          .lot_size = 1,
                          .min_order_quantity = 1,
                          .maker_fee_rate = 0.0002,
                          .taker_fee_rate = 0.0005};
}

// The same venue's other perpetual, and a different cost structure under the same fee schedule: one contract is
// a dollar of face value rather than ten, and the minimum increment is five cents against a price near 132,
// which is 3.8 basis points a tick where the BTC contract's half dollar against 6421 is 0.8. A crossing
// therefore pays five times the spread for exactly the same taker rate, which is what makes this the second
// instrument worth registering rather than a second copy of the first. The face value is the venue's published
// contract value and is the one number here that the data cannot re-derive.
inline InstrumentSpec deribit_eth_perpetual_spec()
{
    return InstrumentSpec{.exchange = "deribit",
                          .symbol = "ETH-PERPETUAL",
                          .tick_size = 0.05,
                          .quantity_scale = 1,
                          .unit_notional_usd = 1.0,
                          .lot_size = 1,
                          .min_order_quantity = 1,
                          .maker_fee_rate = 0.0002,
                          .taker_fee_rate = 0.0005};
}

// One venue, three symbols, and one invariant: one contract is the venue's minimum order, so the minimum is the contract
// value times the scale rather than a figure copied from the symbol above it. The copy is not hypothetical -- the first
// version of the ETH factory carried BTC's 10000 and was ten times too small, and `l2_replay_test` pins all three minima
// so that the arithmetic, not the memory, is what a reader checks.
inline InstrumentSpec okx_swap_spec(const std::string& symbol, double tick_size, double contract_size,
                                    uint64_t quantity_scale = 1000000)
{
    return InstrumentSpec{.exchange = "okx",
                          .symbol = symbol,
                          .tick_size = tick_size,
                          .quantity_scale = quantity_scale,
                          .lot_size = 1,
                          .min_order_quantity =
                              static_cast<uint64_t>(contract_size * static_cast<double>(quantity_scale) + 0.5),
                          .contract_size = contract_size,
                          .maker_fee_rate = 0.0002,
                          .taker_fee_rate = 0.0005};
}

// A linear swap, so the unit value is the traded price times the base amount the contract carries, which is
// what the zero in unit_notional_usd means. The derived order size that strategy_factory computes from
// quantity_scale is a thousandth of a base unit here and therefore below the venue's one contract minimum,
// so a run on this instrument sets --order-size and --inventory-limit explicitly.
inline InstrumentSpec okx_btc_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("BTC-USDT-SWAP", 0.1, 0.01, quantity_scale);
}

// The same venue's ETH swap: one contract carries 0.1 ETH against BTC's 0.01, the tick is a cent instead of a tenth
// of a dollar, and the fee is the venue's schedule unchanged. Registering it makes the venue's own BTC/ETH pair
// measurable with one command, which is the comparison the maker line needs: on this venue the two symbols quote
// almost the same fraction of a basis point per tick, so a difference between them cannot be the tick.
inline InstrumentSpec okx_eth_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("ETH-USDT-SWAP", 0.01, 0.1, quantity_scale);
}
// The first swap the pre-registered screen passed on both halves (`docs/archive/studies.md`): a tenth of a cent tick on
// a token under a dollar, one contract carrying ten of them, and a half spread the venue's own book quotes at 8.51 bps
// against the 2 it charges to rest -- 4.25 times the fee, where BTC quotes 0.01. The two symbols that screen passed
// before this one are equities (AAPL and TSLA) and both failed the measurement that followed, so this instrument is
// registered to be measured and not because it is expected to pass.
inline InstrumentSpec okx_up_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("UP-USDT-SWAP", 0.0001, 10.0, quantity_scale);
}
// The second instrument the screen's capture column ranked, and the first whose 400-level depth came from the venue's
// portal rather than from a public route (`tools/fetch/fetch_okx_trades.py` names that limit): a tenth of a cent tick, one
// contract carrying ten tokens, and -- measured by the screen on 2026-11-25 -- a half spread of 7.34 bps over a two-tick
// book, which is 22.03 bps of capture for a quote three ticks behind the touch, the widest of 555 instruments. Registered
// to be measured, and for the same reason UP was: the capture column is a screen and not a result.
inline InstrumentSpec okx_dna_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("DNA-USDT-SWAP", 0.0001, 10.0, quantity_scale);
}
// The four instruments the screen's capture ranking of 2026-11-25 put in the two groups the measured instruments define
// (`tools/study/okx_download_rank.py`). Registered by name for the same reason UP and DNA are -- a registered symbol is
// a claim that its numbers are re-derivable -- and each of the three facts comes from the venue's own instrument table:
// SSV quotes 0.001 against a price near 0.19 (5.4 bps a tick) and one contract carries 0.1 of it, NES and PIEVERSE quote
// 0.0001 with ten tokens a contract, and CT quotes 0.00001 -- the narrowest tick here, 0.76 bps, which is why its
// distance was measured in basis points rather than in ticks.
inline InstrumentSpec okx_ssv_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("SSV-USDT-SWAP", 0.001, 0.1, quantity_scale);
}
inline InstrumentSpec okx_nes_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("NES-USDT-SWAP", 0.0001, 10.0, quantity_scale);
}
inline InstrumentSpec okx_ct_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("CT-USDT-SWAP", 0.00001, 10.0, quantity_scale);
}
inline InstrumentSpec okx_pieverse_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("PIEVERSE-USDT-SWAP", 0.0001, 10.0, quantity_scale);
}
// The full-market screen's 2026-12-08 shortlist (the tick/spread/volume gates on the host's own snapshot): six untested
// swaps that pass the same hard rules UP passed. Registered by name for the same reason as the earlier entries -- a
// registered symbol is a claim that its numbers are re-derivable -- with each tick and contract value from the venue's
// own instrument table (the market-scan snapshot, 2026-12-08): WLFI and SAPIEN quote a hundredth of a cent, CP and SPK
// a thousandth with a hundred tokens a contract, BMNR a cent with one, and EDGE a hundredth of a cent with ten.
inline InstrumentSpec okx_wlfi_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("WLFI-USDT-SWAP", 0.00001, 10.0, quantity_scale);
}
inline InstrumentSpec okx_cp_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("CP-USDT-SWAP", 0.000001, 100.0, quantity_scale);
}
inline InstrumentSpec okx_bmnr_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("BMNR-USDT-SWAP", 0.01, 1.0, quantity_scale);
}
inline InstrumentSpec okx_sapien_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("SAPIEN-USDT-SWAP", 0.00001, 10.0, quantity_scale);
}
inline InstrumentSpec okx_spk_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("SPK-USDT-SWAP", 0.00001, 100.0, quantity_scale);
}
inline InstrumentSpec okx_edge_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("EDGE-USDT-SWAP", 0.0001, 10.0, quantity_scale);
}
// The 29-pool's corrected Stage A/B Top 7 (2026-12-09): the pooled passers above the original six; each spec from the
// same 2026-12-08 venue snapshot (tick and ctVal as the venue lists them). Registered for the Stage C replay, for the
// reason the earlier entries give -- a registered symbol is a re-derivable measurement, not a recommendation.
inline InstrumentSpec okx_coai_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("COAI-USDT-SWAP", 0.0001, 0.1, quantity_scale);
}
inline InstrumentSpec okx_softbank_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("SOFTBANK-USDT-SWAP", 0.01, 1.0, quantity_scale);
}

// The P4 admission batch's seven crypto ranks 9-16 (2026-12-09): none was in the registry and the replay refuses an
// unregistered symbol before a fill. Tick and contract value from the venue's own table through the host's 2026-12-08
// snapshot (out/runtime/market-scan/scan.csv), the same source the batches above name; registered to be measured.
inline InstrumentSpec okx_quant_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("QUANT-USDT-SWAP", 0.1, 0.01, quantity_scale);
}
inline InstrumentSpec okx_lpt_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("LPT-USDT-SWAP", 0.001, 0.1, quantity_scale);
}
inline InstrumentSpec okx_flow_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("FLOW-USDT-SWAP", 0.00001, 10.0, quantity_scale);
}
inline InstrumentSpec okx_order_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("ORDER-USDT-SWAP", 0.00001, 10.0, quantity_scale);
}
inline InstrumentSpec okx_lqty_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("LQTY-USDT-SWAP", 0.0001, 1.0, quantity_scale);
}
inline InstrumentSpec okx_ygg_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("YGG-USDT-SWAP", 0.00001, 1.0, quantity_scale);
}
inline InstrumentSpec okx_auction_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("AUCTION-USDT-SWAP", 0.001, 0.1, quantity_scale);
}
inline InstrumentSpec okx_smci_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("SMCI-USDT-SWAP", 0.01, 1.0, quantity_scale);
}
inline InstrumentSpec okx_prove_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("PROVE-USDT-SWAP", 0.0001, 1.0, quantity_scale);
}
inline InstrumentSpec okx_bio_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("BIO-USDT-SWAP", 0.00001, 1.0, quantity_scale);
}
inline InstrumentSpec okx_cvx_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("CVX-USDT-SWAP", 0.001, 1.0, quantity_scale);
}
// The eight instruments the screen ranked after the first four. Every figure here was read from the venue's own
// instrument list on 2026-11-25 (`/api/v5/public/instruments?instType=SWAP`), because guessing a tick or a contract
// value is the failure this table exists to prevent: OL's tick is 1e-6 and its contract is 100 tokens, while BLUR's
// tick is 1e-6 on a contract of 10 -- a sweep handed the wrong tick cuts a book at a resolution the venue never used,
// and a wrong ctVal prices every fill by the wrong factor without failing anywhere.
inline InstrumentSpec okx_ol_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("OL-USDT-SWAP", 0.000001, 100.0, quantity_scale);
}
inline InstrumentSpec okx_pros_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("PROS-USDT-SWAP", 0.0001, 1.0, quantity_scale);
}
inline InstrumentSpec okx_blur_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("BLUR-USDT-SWAP", 0.000001, 10.0, quantity_scale);
}
inline InstrumentSpec okx_dgai_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("DGAI-USDT-SWAP", 0.0001, 10.0, quantity_scale);
}
inline InstrumentSpec okx_grvt_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("GRVT-USDT-SWAP", 0.00001, 10.0, quantity_scale);
}
inline InstrumentSpec okx_one_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("ONE-USDT-SWAP", 0.0000001, 100.0, quantity_scale);
}
// The other three D3 survivors, each figure read from the venue's own instrument list on 2026-12-02 (the same source
// the table above names): MOVE carries ten tokens a contract at a 1e-6 tick, AT and SLX the same contract at 1e-5.
// Registered to be measured, for the same reason UP and DNA are -- a registered symbol is a claim its numbers are
// re-derivable.
inline InstrumentSpec okx_move_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("MOVE-USDT-SWAP", 0.000001, 10.0, quantity_scale);
}
inline InstrumentSpec okx_at_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("AT-USDT-SWAP", 0.00001, 10.0, quantity_scale);
}
inline InstrumentSpec okx_slx_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("SLX-USDT-SWAP", 0.00001, 10.0, quantity_scale);
}
inline InstrumentSpec okx_baby_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("BABY-USDT-SWAP", 0.000001, 10.0, quantity_scale);
}
inline InstrumentSpec okx_allo_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("ALLO-USDT-SWAP", 0.00001, 10.0, quantity_scale);
}

// The v3 screen's Top-10 candidates (2026-12-09): nine swaps the q75 Stage A/B and the single OOS test sent to
// Stage C, none of them in the registry before. Each tick and contract value comes from the venue's own instrument
// table through the host's 2026-12-08 snapshot (`out/runtime/market-scan/scan.csv`, the same source the earlier
// batches name); a wrong tick or contract value prices every fill by the wrong factor without failing anywhere, so
// the numbers are copied from that table and the comment names the source. Registered to be measured -- a registered
// symbol is a claim that its numbers are re-derivable, not a recommendation.
inline InstrumentSpec okx_ada_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("ADA-USDT-SWAP", 0.0001, 100.0, quantity_scale);
}
inline InstrumentSpec okx_parti_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("PARTI-USDT-SWAP", 0.00001, 10.0, quantity_scale);
}
inline InstrumentSpec okx_mmt_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("MMT-USDT-SWAP", 0.0001, 10.0, quantity_scale);
}
inline InstrumentSpec okx_minimax_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("MINIMAX-USDT-SWAP", 0.01, 1.0, quantity_scale);
}
inline InstrumentSpec okx_fet_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("FET-USDT-SWAP", 0.0001, 10.0, quantity_scale);
}
inline InstrumentSpec okx_crv_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("CRV-USDT-SWAP", 0.0001, 1.0, quantity_scale);
}
inline InstrumentSpec okx_wld_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("WLD-USDT-SWAP", 0.0001, 1.0, quantity_scale);
}
inline InstrumentSpec okx_aeon_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("AEON-USDT-SWAP", 0.00001, 10.0, quantity_scale);
}
inline InstrumentSpec okx_jellyjelly_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("JELLYJELLY-USDT-SWAP", 0.00001, 100.0, quantity_scale);
}

// The 7-day OOS refresh's one new Top-10 entrant (2026-12-09, after the P4 backfill published the 2026-12-07
// evening tape): XIAOMI-USDT-SWAP, tick 0.001 on a contract of one token at the 2026-12-08 snapshot's 3.171 price
// (3.15 bps a tick). Registered to be measured, same source and same reason as the nine above.
inline InstrumentSpec okx_xiaomi_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("XIAOMI-USDT-SWAP", 0.001, 1.0, quantity_scale);
}

// The R1 robustness screen's eight survivors (2026-12-09): the Stage B passers that cleared the pulse/trend filters and
// the stability ranking, sent to the 23-day validation. None was in the registry; the replay refuses an unregistered
// symbol by name before a fill. Each tick and contract value is the venue's own instrument table through the host's
// 2026-12-08 snapshot (`out/runtime/market-scan/scan.csv`), the same source the batches above name; registered to be
// measured, not as a recommendation.
inline InstrumentSpec okx_trb_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("TRB-USDT-SWAP", 0.01, 0.1, quantity_scale);
}
inline InstrumentSpec okx_icp_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("ICP-USDT-SWAP", 0.001, 0.01, quantity_scale);
}
inline InstrumentSpec okx_jto_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("JTO-USDT-SWAP", 0.0001, 1.0, quantity_scale);
}
inline InstrumentSpec okx_render_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("RENDER-USDT-SWAP", 0.001, 1.0, quantity_scale);
}
inline InstrumentSpec okx_aixbt_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("AIXBT-USDT-SWAP", 0.00001, 10.0, quantity_scale);
}
inline InstrumentSpec okx_hmstr_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("HMSTR-USDT-SWAP", 0.0000001, 100.0, quantity_scale);
}
inline InstrumentSpec okx_xtz_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("XTZ-USDT-SWAP", 0.0001, 1.0, quantity_scale);
}
inline InstrumentSpec okx_pi_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("PI-USDT-SWAP", 0.00001, 1.0, quantity_scale);
}
// in this repository where the fee is not a multiple of a tick — one tick on a hundred dollar share is one
// basis point, and a retail commission of a few tenths of a cent a share is a fraction of it, where the
// perpetuals this repository traded before paid tens of ticks or more. The commission is per share and the rate
// is zero, because that is how a US broker prices an equity fill; the default is the tiered rate of a large
// retail broker, and a zero-commission plan is `fee_per_share = 0.0`.
inline InstrumentSpec us_equity_spec(const std::string& symbol, double fee_per_share = 0.0035)
{
    return InstrumentSpec{.exchange = "iex",
                          .symbol = symbol,
                          .tick_size = 0.01,
                          // IEX publishes sizes in shares, so one quantity unit is one share and its USD value
                          // is the traded price, the spot case.
                          .quantity_scale = 1,
                          .unit_notional_usd = 0.0,
                          .lot_size = 1,
                          .min_order_quantity = 1,
                          .maker_fee_rate = 0.0,
                          .taker_fee_rate = 0.0,
                          .fee_per_share = fee_per_share};
}

// A CME micro E-mini S&P 500 future as Databento publishes it: a quarter point tick, a five dollar multiplier,
// and a commission charged per contract rather than as a fraction of notional. It is the first instrument here
// whose fee is a fraction of one tick — a retail round turn of about a dollar against a tick worth 1.25 — and
// whose market a Hong Kong personal account can reach, which is what the fee question needed. One quantity unit
// is one contract, so the multiplier is what makes a unit worth five times its price.
inline InstrumentSpec micro_es_spec(const std::string& symbol = "MESZ6",
                                    double fee_per_contract = 0.62)
{
    return InstrumentSpec{.exchange = "glbx",
                          .symbol = symbol,
                          .tick_size = 0.25,
                          .quantity_scale = 1,
                          .unit_notional_usd = 0.0,
                          .multiplier = 5.0,
                          .lot_size = 1,
                          .min_order_quantity = 1,
                          .maker_fee_rate = 0.0,
                          .taker_fee_rate = 0.0,
                          .fee_per_share = fee_per_contract};
}

// Bybit's TRUMPUSDT linear perpetual: the one free-data candidate whose one-tick book nearly pays the venue's
// starter maker fee. The screen over 2026-11-25..12-01 read a half spread of 5.78-7.19 bps -- always a one-tick
// book at the 0.001 tick, 11.5 bps -- against a 2 bps maker fee: 2.91x on the worst day and 3.12-3.59x on four
// of seven, with 0.55-7.80 trade prints a second. Bybit quotes quantity in base coin on a 0.1 step, so engine
// units are 1e-6 base (quantity_scale) and one quantity unit of the feed (one base token) carries contract_size
// 1; the taker is 0.055 percent and the maker 0.02 percent, read from the venue's own instrument table and fee
// schedule on 2026-12-04. Registered to be measured, not because the screen is a result.
inline InstrumentSpec bybit_trump_perpetual_spec(uint64_t quantity_scale = 1000000)
{
    return InstrumentSpec{.exchange = "bybit",
                          .symbol = "TRUMPUSDT",
                          .tick_size = 0.001,
                          .quantity_scale = quantity_scale,
                          .lot_size = 1,
                          .min_order_quantity = 100000,
                          .contract_size = 1.0,
                          .maker_fee_rate = 0.0002,
                          .taker_fee_rate = 0.00055};
}

// The Stage-2 universe scan's nine finalists (2026-12-13), promoted from the scan's Stage-0 table (tickSz and ctVal
// are the venue's own instrument table). The same-window verdict they carry is recorded in the scan's
// stage2_settled_gate.md; before this registration the batch needed an ignored research copy of this header, so the
// numbers could not be re-derived from the tree. The specs are pure metadata: no parser default, no live key, no
// behavior changes for the recorded seats.

inline InstrumentSpec okx_fogo_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("FOGO-USDT-SWAP", 0.000001, 10.0, quantity_scale);
}

inline InstrumentSpec okx_ar_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("AR-USDT-SWAP", 0.001, 0.1, quantity_scale);
}

inline InstrumentSpec okx_sushi_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("SUSHI-USDT-SWAP", 0.0001, 1.0, quantity_scale);
}

inline InstrumentSpec okx_gala_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("GALA-USDT-SWAP", 0.000001, 10.0, quantity_scale);
}

inline InstrumentSpec okx_pippin_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("PIPPIN-USDT-SWAP", 0.00001, 10.0, quantity_scale);
}

inline InstrumentSpec okx_snx_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("SNX-USDT-SWAP", 0.0001, 1.0, quantity_scale);
}

inline InstrumentSpec okx_wif_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("WIF-USDT-SWAP", 0.0001, 1.0, quantity_scale);
}

inline InstrumentSpec okx_f_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("F-USDT-SWAP", 0.000001, 100.0, quantity_scale);
}

inline InstrumentSpec okx_dood_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("DOOD-USDT-SWAP", 0.000001, 1000.0, quantity_scale);
}

// The wide-pool screen's 32 unregistered crypto perpetuals (2026-12-24 snapshot: tickSz and ctVal are the
// venue's own instrument table, `research/okx_wide_pool/raw/instruments.json`; the frozen candidate list is
// `research/okx_wide_pool/candidates_2026-12-24.csv`). Pure metadata on the same OKX convention as the specs
// above: tick and contract size from the venue, quantity scale 1e6, maker/taker 2/5 bps, no parser default,
// no live key; adding them moves no existing symbol. The `--target-notional-usd` / `--usd-cap-k` paths size
// integer real contracts, so a name whose one contract exceeds $4.30 is a coarse-contract cell in the P2
// matrix and is reported separately.

inline InstrumentSpec okx_ondo_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("ONDO-USDT-SWAP", 0.0001, 10.0, quantity_scale);
}

inline InstrumentSpec okx_kaito_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("KAITO-USDT-SWAP", 0.0001, 1.0, quantity_scale);
}

inline InstrumentSpec okx_atom_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("ATOM-USDT-SWAP", 0.001, 1.0, quantity_scale);
}

inline InstrumentSpec okx_kat_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("KAT-USDT-SWAP", 0.000001, 100.0, quantity_scale);
}

inline InstrumentSpec okx_xpl_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("XPL-USDT-SWAP", 0.00001, 10.0, quantity_scale);
}

inline InstrumentSpec okx_lab_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("LAB-USDT-SWAP", 0.00001, 10.0, quantity_scale);
}

inline InstrumentSpec okx_ldo_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("LDO-USDT-SWAP", 0.0001, 1.0, quantity_scale);
}

inline InstrumentSpec okx_meme_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("MEME-USDT-SWAP", 0.0000001, 100.0, quantity_scale);
}

inline InstrumentSpec okx_tia_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("TIA-USDT-SWAP", 0.0001, 1.0, quantity_scale);
}

inline InstrumentSpec okx_pengu_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("PENGU-USDT-SWAP", 0.000001, 100.0, quantity_scale);
}

inline InstrumentSpec okx_near_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("NEAR-USDT-SWAP", 0.001, 10.0, quantity_scale);
}

inline InstrumentSpec okx_ake_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("AKE-USDT-SWAP", 0.0000001, 100.0, quantity_scale);
}

inline InstrumentSpec okx_ethfi_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("ETHFI-USDT-SWAP", 0.0001, 1.0, quantity_scale);
}

inline InstrumentSpec okx_pump_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("PUMP-USDT-SWAP", 0.000001, 1000.0, quantity_scale);
}

inline InstrumentSpec okx_inj_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("INJ-USDT-SWAP", 0.001, 0.1, quantity_scale);
}

inline InstrumentSpec okx_op_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("OP-USDT-SWAP", 0.00001, 1.0, quantity_scale);
}

inline InstrumentSpec okx_fil_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("FIL-USDT-SWAP", 0.0001, 0.1, quantity_scale);
}

inline InstrumentSpec okx_apt_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("APT-USDT-SWAP", 0.0001, 1.0, quantity_scale);
}

inline InstrumentSpec okx_grass_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("GRASS-USDT-SWAP", 0.0001, 1.0, quantity_scale);
}

inline InstrumentSpec okx_aave_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("AAVE-USDT-SWAP", 0.01, 0.1, quantity_scale);
}

inline InstrumentSpec okx_sui_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("SUI-USDT-SWAP", 0.0001, 1.0, quantity_scale);
}

inline InstrumentSpec okx_chz_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("CHZ-USDT-SWAP", 0.000001, 10.0, quantity_scale);
}

inline InstrumentSpec okx_shib_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("SHIB-USDT-SWAP", 0.000000001, 1e+06, quantity_scale);
}

inline InstrumentSpec okx_dash_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("DASH-USDT-SWAP", 0.01, 0.01, quantity_scale);
}

inline InstrumentSpec okx_hbar_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("HBAR-USDT-SWAP", 0.00001, 100.0, quantity_scale);
}

inline InstrumentSpec okx_data_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("DATA-USDT-SWAP", 0.00001, 10.0, quantity_scale);
}

inline InstrumentSpec okx_avax_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("AVAX-USDT-SWAP", 0.001, 1.0, quantity_scale);
}

inline InstrumentSpec okx_cc_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("CC-USDT-SWAP", 0.00001, 10.0, quantity_scale);
}

inline InstrumentSpec okx_okb_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("OKB-USDT-SWAP", 0.01, 0.01, quantity_scale);
}

inline InstrumentSpec okx_gram_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("GRAM-USDT-SWAP", 0.0001, 1.0, quantity_scale);
}

inline InstrumentSpec okx_xlm_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("XLM-USDT-SWAP", 0.00001, 100.0, quantity_scale);
}

inline InstrumentSpec okx_doge_swap_spec(uint64_t quantity_scale = 1000000)
{
    return okx_swap_spec("DOGE-USDT-SWAP", 0.00001, 1000.0, quantity_scale);
}

// Binary outcome shares on Polymarket and Kalshi (the 2026-12-15 Phase A cut): one quantity unit is one share
// of a YES contract on a binary market, which pays $1 at resolution and $0 otherwise. So `unit_notional_usd`
// is zero and one share is worth its traded price in dollars -- the traded probability -- exactly as the spot
// case; there is no contract multiplier, no funding and no liquidation. `contract_size` is 1.0 because a share
// is a share, and `quantity_scale` is a million so the engine's integer size carries six decimals of a share.
// The venue minimum is the `min_order_quantity` a caller is refused below, expressed in those engine units:
// Polymarket's five shares and Kalshi's one contract. The tick is the market's price grid: a thousandth of a
// dollar on the finer Polymarket series and on Kalshi's tapered deci-cent tail, one cent on the coarser
// Polymarket series and Kalshi's standard grid. Registered because the replay refuses an unregistered symbol
// before a fill, and reusing an OKX symbol would misprice tick, contract size and fee.
//
// Phase A deliberately leaves `maker_fee_rate` and `taker_fee_rate` at zero rather than guessing a linear
// rate: a binary venue's taker fee is probability dependent -- Polymarket's category schedule and Kalshi's
// `fee_multiplier * 0.07 * P * (1-P)`, rounded up per order -- so a rate proportional to notional would
// misprice every fill away from P = 0.5. The research ledger and its settled audit (`binary_settled.py`)
// post-process the probability-dependent fee from the fill's own price; the engine's linear schedule is not
// used to fake it. "0 bps maker fee" is not assumed for the taker or for the window-flatten control.
inline InstrumentSpec binary_share_spec(const std::string& exchange, const std::string& symbol,
                                        double tick_size, uint64_t min_order_quantity)
{
    return InstrumentSpec{.exchange = exchange,
                          .symbol = symbol,
                          .tick_size = tick_size,
                          .quantity_scale = 1000000,
                          .unit_notional_usd = 0.0,
                          .multiplier = 1.0,
                          .lot_size = 1,
                          .min_order_quantity = min_order_quantity,
                          .contract_size = 1.0,
                          .maker_fee_rate = 0.0,
                          .taker_fee_rate = 0.0};
}

// The finer Polymarket binary series, quoted on a thousandth-of-a-dollar grid; the venue's five-share minimum
// is 5,000,000 engine units.
inline InstrumentSpec poly_bin_001_spec()
{
    return binary_share_spec("polymarket", "POLY-BIN-001", 0.001, 5000000);
}

// The coarser Polymarket binary series, quoted in cents; same five-share minimum.
inline InstrumentSpec poly_bin_01_spec()
{
    return binary_share_spec("polymarket", "POLY-BIN-01", 0.01, 5000000);
}

// Kalshi's binary contract, quoted in cents with a one-contract minimum (1,000,000 engine units).  The tapered
// deci-cent series also quotes 0.001 in the tails; a 0.001-priced level cannot be represented on a cent grid, so
// the fine grid gets its own symbol rather than rounding the tail away (measured 2026-10-25 KXBTC15M: 28.1% of
// trades are sub-cent, all in the tails).
inline InstrumentSpec kalshi_bin_01_spec()
{
    return binary_share_spec("kalshi", "KALSHI-BIN-01", 0.01, 1000000);
}

inline InstrumentSpec kalshi_bin_001_spec()
{
    return binary_share_spec("kalshi", "KALSHI-BIN-001", 0.001, 1000000);
}

// The two exchanges whose contracts are binary outcome shares.  A run on one of them scores prints in probability
// space: a one-cent move at 0.50 is 200 bps and near 0.01 it is unbounded, so the perp-oriented bps threshold is not
// a meaningful dislocation ruler there.  The engine uses this predicate, not the symbol name, to pick the rule.
inline bool binary_outcome_exchange(const std::string& exchange)
{
    return exchange == "polymarket" || exchange == "kalshi";
}

// The specification this repository carries for a symbol, looked up by the name the feeds, the instruments
// and the funding files all use. False means nothing is registered for it, and a caller says what it was
// looking for rather than getting a default that would price the wrong instrument.
inline bool instrument_spec_of(const std::string& symbol, InstrumentSpec& out)
{
    if (symbol == "BTCUSDT")
    {
        out = btc_usdt_spec();
        return true;
    }
    if (symbol == "XRPUSDT")
    {
        out = xrp_usdt_swap_spec();
        return true;
    }
    if (symbol == "DOGEUSDT")
    {
        out = doge_usdt_swap_spec();
        return true;
    }
    if (symbol == "BTC-PERPETUAL")
    {
        out = deribit_btc_perpetual_spec();
        return true;
    }
    if (symbol == "ETH-PERPETUAL")
    {
        out = deribit_eth_perpetual_spec();
        return true;
    }
    if (symbol == "BTC-USDT-SWAP")
    {
        out = okx_btc_swap_spec();
        return true;
    }
    if (symbol == "ETH-USDT-SWAP")
    {
        out = okx_eth_swap_spec();
        return true;
    }
    if (symbol == "UP-USDT-SWAP")
    {
        out = okx_up_swap_spec();
        return true;
    }
    if (symbol == "DNA-USDT-SWAP")
    {
        out = okx_dna_swap_spec();
        return true;
    }
    if (symbol == "SSV-USDT-SWAP")
    {
        out = okx_ssv_swap_spec();
        return true;
    }
    if (symbol == "NES-USDT-SWAP")
    {
        out = okx_nes_swap_spec();
        return true;
    }
    if (symbol == "CT-USDT-SWAP")
    {
        out = okx_ct_swap_spec();
        return true;
    }
    if (symbol == "PIEVERSE-USDT-SWAP")
    {
        out = okx_pieverse_swap_spec();
        return true;
    }
    if (symbol == "WLFI-USDT-SWAP")
    {
        out = okx_wlfi_swap_spec();
        return true;
    }
    if (symbol == "CP-USDT-SWAP")
    {
        out = okx_cp_swap_spec();
        return true;
    }
    if (symbol == "BMNR-USDT-SWAP")
    {
        out = okx_bmnr_swap_spec();
        return true;
    }
    if (symbol == "SAPIEN-USDT-SWAP")
    {
        out = okx_sapien_swap_spec();
        return true;
    }
    if (symbol == "SPK-USDT-SWAP")
    {
        out = okx_spk_swap_spec();
        return true;
    }
    if (symbol == "EDGE-USDT-SWAP")
    {
        out = okx_edge_swap_spec();
        return true;
    }
    if (symbol == "COAI-USDT-SWAP")
    {
        out = okx_coai_swap_spec();
        return true;
    }
    if (symbol == "SOFTBANK-USDT-SWAP")
    {
        out = okx_softbank_swap_spec();
        return true;
    }
    if (symbol == "QUANT-USDT-SWAP") { out = okx_quant_swap_spec(); return true; }
    if (symbol == "LPT-USDT-SWAP") { out = okx_lpt_swap_spec(); return true; }
    if (symbol == "FLOW-USDT-SWAP") { out = okx_flow_swap_spec(); return true; }
    if (symbol == "ORDER-USDT-SWAP") { out = okx_order_swap_spec(); return true; }
    if (symbol == "LQTY-USDT-SWAP") { out = okx_lqty_swap_spec(); return true; }
    if (symbol == "YGG-USDT-SWAP") { out = okx_ygg_swap_spec(); return true; }
    if (symbol == "AUCTION-USDT-SWAP")
    {
        out = okx_auction_swap_spec();
        return true;
    }
    if (symbol == "SMCI-USDT-SWAP")
    {
        out = okx_smci_swap_spec();
        return true;
    }
    if (symbol == "PROVE-USDT-SWAP")
    {
        out = okx_prove_swap_spec();
        return true;
    }
    if (symbol == "BIO-USDT-SWAP")
    {
        out = okx_bio_swap_spec();
        return true;
    }
    if (symbol == "CVX-USDT-SWAP")
    {
        out = okx_cvx_swap_spec();
        return true;
    }
    if (symbol == "OL-USDT-SWAP")
    {
        out = okx_ol_swap_spec();
        return true;
    }
    if (symbol == "PROS-USDT-SWAP")
    {
        out = okx_pros_swap_spec();
        return true;
    }
    if (symbol == "BLUR-USDT-SWAP")
    {
        out = okx_blur_swap_spec();
        return true;
    }
    if (symbol == "DGAI-USDT-SWAP")
    {
        out = okx_dgai_swap_spec();
        return true;
    }
    if (symbol == "GRVT-USDT-SWAP")
    {
        out = okx_grvt_swap_spec();
        return true;
    }
    if (symbol == "ONE-USDT-SWAP")
    {
        out = okx_one_swap_spec();
        return true;
    }
    if (symbol == "MOVE-USDT-SWAP")
    {
        out = okx_move_swap_spec();
        return true;
    }
    if (symbol == "AT-USDT-SWAP")
    {
        out = okx_at_swap_spec();
        return true;
    }
    if (symbol == "SLX-USDT-SWAP")
    {
        out = okx_slx_swap_spec();
        return true;
    }
    if (symbol == "BABY-USDT-SWAP")
    {
        out = okx_baby_swap_spec();
        return true;
    }
    if (symbol == "ALLO-USDT-SWAP")
    {
        out = okx_allo_swap_spec();
        return true;
    }
    // The v3 Top-10's nine unregistered symbols (2026-12-09): the Stage C replay resolves the instrument here.
    if (symbol == "ADA-USDT-SWAP") { out = okx_ada_swap_spec(); return true; }
    if (symbol == "PARTI-USDT-SWAP") { out = okx_parti_swap_spec(); return true; }
    if (symbol == "MMT-USDT-SWAP") { out = okx_mmt_swap_spec(); return true; }
    if (symbol == "MINIMAX-USDT-SWAP") { out = okx_minimax_swap_spec(); return true; }
    if (symbol == "FET-USDT-SWAP") { out = okx_fet_swap_spec(); return true; }
    if (symbol == "CRV-USDT-SWAP") { out = okx_crv_swap_spec(); return true; }
    if (symbol == "WLD-USDT-SWAP") { out = okx_wld_swap_spec(); return true; }
    if (symbol == "AEON-USDT-SWAP") { out = okx_aeon_swap_spec(); return true; }
    if (symbol == "JELLYJELLY-USDT-SWAP") { out = okx_jellyjelly_swap_spec(); return true; }
    if (symbol == "XIAOMI-USDT-SWAP") { out = okx_xiaomi_swap_spec(); return true; }
    if (symbol == "TRB-USDT-SWAP") { out = okx_trb_swap_spec(); return true; }
    if (symbol == "ICP-USDT-SWAP") { out = okx_icp_swap_spec(); return true; }
    if (symbol == "JTO-USDT-SWAP") { out = okx_jto_swap_spec(); return true; }
    if (symbol == "RENDER-USDT-SWAP") { out = okx_render_swap_spec(); return true; }
    if (symbol == "AIXBT-USDT-SWAP") { out = okx_aixbt_swap_spec(); return true; }
    if (symbol == "HMSTR-USDT-SWAP") { out = okx_hmstr_swap_spec(); return true; }
    if (symbol == "XTZ-USDT-SWAP") { out = okx_xtz_swap_spec(); return true; }
    if (symbol == "PI-USDT-SWAP") { out = okx_pi_swap_spec(); return true; }
    if (symbol == "SPY")
    {
        out = us_equity_spec(symbol);
        return true;
    }
    // The two symbols the pre-registered screen in docs/ROADMAP.md passed, given the specification an ETF gets:
    // one cent tick, one share per unit, a retail commission per share. They are registered by name rather than
    // by rule because a registered symbol is a claim that its numbers are re-derivable, and two named symbols
    // keep that claim small.
    if (symbol == "AAPL" || symbol == "TSLA")
    {
        out = us_equity_spec(symbol);
        return true;
    }
    // The three the second screen passed under the account's own schedule (2026-10-02): the spread at their
    // trades is 7.5, 10.8 and 12.6 times the round turn of that schedule and all three are above the activity
    // floor, where AAPL fails the same rule at 2.57 and TSLA passes at 4.13. Registered the same way, and for the
    // same reason, as the two above.
    if (symbol == "MSTR" || symbol == "MU" || symbol == "AMD")
    {
        out = us_equity_spec(symbol);
        return true;
    }
    if (symbol == "MESZ6")
    {
        out = micro_es_spec(symbol);
        return true;
    }
    if (symbol == "TRUMPUSDT")
    {
        out = bybit_trump_perpetual_spec();
        return true;
    }
    if (symbol == "FOGO-USDT-SWAP")
    {
        out = okx_fogo_swap_spec();
        return true;
    }
    if (symbol == "AR-USDT-SWAP")
    {
        out = okx_ar_swap_spec();
        return true;
    }
    if (symbol == "SUSHI-USDT-SWAP")
    {
        out = okx_sushi_swap_spec();
        return true;
    }
    if (symbol == "GALA-USDT-SWAP")
    {
        out = okx_gala_swap_spec();
        return true;
    }
    if (symbol == "PIPPIN-USDT-SWAP")
    {
        out = okx_pippin_swap_spec();
        return true;
    }
    if (symbol == "SNX-USDT-SWAP")
    {
        out = okx_snx_swap_spec();
        return true;
    }
    if (symbol == "WIF-USDT-SWAP")
    {
        out = okx_wif_swap_spec();
        return true;
    }
    if (symbol == "F-USDT-SWAP")
    {
        out = okx_f_swap_spec();
        return true;
    }
    if (symbol == "DOOD-USDT-SWAP")
    {
        out = okx_dood_swap_spec();
        return true;
    }
    // The binary outcome shares of the Phase A Polymarket/Kalshi cut: one market per run, the YES book as the
    // canonical replay book. See the spec block above for why the engine's linear maker/taker rates are zero.
    if (symbol == "POLY-BIN-001")
    {
        out = poly_bin_001_spec();
        return true;
    }
    if (symbol == "POLY-BIN-01")
    {
        out = poly_bin_01_spec();
        return true;
    }
    if (symbol == "KALSHI-BIN-01")
    {
        out = kalshi_bin_01_spec();
        return true;
    }
    if (symbol == "KALSHI-BIN-001")
    {
        out = kalshi_bin_001_spec();
        return true;
    }

    if (symbol == "ONDO-USDT-SWAP")
    {
        out = okx_ondo_swap_spec();
        return true;
    }

    if (symbol == "KAITO-USDT-SWAP")
    {
        out = okx_kaito_swap_spec();
        return true;
    }

    if (symbol == "ATOM-USDT-SWAP")
    {
        out = okx_atom_swap_spec();
        return true;
    }

    if (symbol == "KAT-USDT-SWAP")
    {
        out = okx_kat_swap_spec();
        return true;
    }

    if (symbol == "XPL-USDT-SWAP")
    {
        out = okx_xpl_swap_spec();
        return true;
    }

    if (symbol == "LAB-USDT-SWAP")
    {
        out = okx_lab_swap_spec();
        return true;
    }

    if (symbol == "LDO-USDT-SWAP")
    {
        out = okx_ldo_swap_spec();
        return true;
    }

    if (symbol == "MEME-USDT-SWAP")
    {
        out = okx_meme_swap_spec();
        return true;
    }

    if (symbol == "TIA-USDT-SWAP")
    {
        out = okx_tia_swap_spec();
        return true;
    }

    if (symbol == "PENGU-USDT-SWAP")
    {
        out = okx_pengu_swap_spec();
        return true;
    }

    if (symbol == "NEAR-USDT-SWAP")
    {
        out = okx_near_swap_spec();
        return true;
    }

    if (symbol == "AKE-USDT-SWAP")
    {
        out = okx_ake_swap_spec();
        return true;
    }

    if (symbol == "ETHFI-USDT-SWAP")
    {
        out = okx_ethfi_swap_spec();
        return true;
    }

    if (symbol == "PUMP-USDT-SWAP")
    {
        out = okx_pump_swap_spec();
        return true;
    }

    if (symbol == "INJ-USDT-SWAP")
    {
        out = okx_inj_swap_spec();
        return true;
    }

    if (symbol == "OP-USDT-SWAP")
    {
        out = okx_op_swap_spec();
        return true;
    }

    if (symbol == "FIL-USDT-SWAP")
    {
        out = okx_fil_swap_spec();
        return true;
    }

    if (symbol == "APT-USDT-SWAP")
    {
        out = okx_apt_swap_spec();
        return true;
    }

    if (symbol == "GRASS-USDT-SWAP")
    {
        out = okx_grass_swap_spec();
        return true;
    }

    if (symbol == "AAVE-USDT-SWAP")
    {
        out = okx_aave_swap_spec();
        return true;
    }

    if (symbol == "SUI-USDT-SWAP")
    {
        out = okx_sui_swap_spec();
        return true;
    }

    if (symbol == "CHZ-USDT-SWAP")
    {
        out = okx_chz_swap_spec();
        return true;
    }

    if (symbol == "SHIB-USDT-SWAP")
    {
        out = okx_shib_swap_spec();
        return true;
    }

    if (symbol == "DASH-USDT-SWAP")
    {
        out = okx_dash_swap_spec();
        return true;
    }

    if (symbol == "HBAR-USDT-SWAP")
    {
        out = okx_hbar_swap_spec();
        return true;
    }

    if (symbol == "DATA-USDT-SWAP")
    {
        out = okx_data_swap_spec();
        return true;
    }

    if (symbol == "AVAX-USDT-SWAP")
    {
        out = okx_avax_swap_spec();
        return true;
    }

    if (symbol == "CC-USDT-SWAP")
    {
        out = okx_cc_swap_spec();
        return true;
    }

    if (symbol == "OKB-USDT-SWAP")
    {
        out = okx_okb_swap_spec();
        return true;
    }

    if (symbol == "GRAM-USDT-SWAP")
    {
        out = okx_gram_swap_spec();
        return true;
    }

    if (symbol == "XLM-USDT-SWAP")
    {
        out = okx_xlm_swap_spec();
        return true;
    }

    if (symbol == "DOGE-USDT-SWAP")
    {
        out = okx_doge_swap_spec();
        return true;
    }

    return false;
}
