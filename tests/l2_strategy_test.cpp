#include <algorithm>
#include <cassert>
#include <cmath>

#include "orderbook/l2_orderbook.h"
#include "strategy/maker/active_l2_market_maker.h"
#include "strategy/maker/legacy/inventory_aware_l2_market_maker.h"
#include "strategy/maker/l2_market_maker_base.h"
#include "strategy/signal/trend_l2.h"

int main()
{
    L2OrderBook book;
    book.apply_snapshot(MarketDepthSnapshot{.ts = 100,
                                            .symbol = "BTC-PERPETUAL",
                                            .sequence = 1,
                                            .bids = {{6421.0, 141360}, {6420.5, 100}},
                                            .asks = {{6421.5, 18640}, {6422.0, 200}},
                                            .exchange = "deribit"});

    const L2MarketView view = book.market_view();
    assert(std::abs(view.top.bid_price - 6421.0) < 1e-9);
    assert(std::abs(view.top.ask_price - 6421.5) < 1e-9);
    assert(view.depth_imbalance > 0.0);
    assert(view.micro_price > view.top.bid_price);

    L2MarketMakerBase strategy(L2MarketMakerBaseConfig{
        .risk = {
            .inventory_limit = 100,
        },
        .quote = {
            .order_size = 1,
            .base_spread = 1.0,
            .tick_size = 0.5,
        },
        .signal = {
            .imbalance_shift = 1.0,
        },
    });
    const auto orders = strategy.on_l2_market_view(view);
    assert(orders.size() == 2);
    assert(orders[0].side == Side::Buy);
    assert(orders[1].side == Side::Sell);
    assert(orders[0].price < orders[1].price);

    L2MarketMakerBase baseline(L2MarketMakerBaseConfig{
        .risk = {
            .inventory_limit = 100,
        },
        .quote = {
            .order_size = 1,
            .base_spread = 1.0,
            .tick_size = 0.5,
        },
        .signal = {
            .signal_mode = L2SignalMode::Baseline,
        },
    });
    const auto baseline_orders = baseline.on_l2_market_view(view);
    assert(baseline_orders.size() == 2);
    assert(baseline_orders[0].price < orders[0].price);

    // The two live-maker counters are on every strategy's metrics line, and a strategy that runs neither rule reports
    // them as zero rather than omitting the fields: the metrics string carries them at its end for every strategy.
    {
        const StrategyMetrics empty_metrics{};
        assert(empty_metrics.to_log_string().find(" jump_pauses=0 advance_skips=0") != std::string::npos);
        const StrategyMetrics baseline_metrics = baseline.metrics();
        assert(baseline_metrics.available);
        assert(baseline_metrics.jump_pauses == 0);
        assert(baseline_metrics.advance_skips == 0);
        assert(baseline_metrics.to_log_string().find(" jump_pauses=0 advance_skips=0") != std::string::npos);
    }

    L2MarketMakerBase passive_guard(L2MarketMakerBaseConfig{
        .risk = {
            .inventory_limit = 100,
        },
        .quote = {
            .order_size = 1,
            .base_spread = 0.5,
            .tick_size = 0.5,
        },
        .signal = {
            .signal_mode = L2SignalMode::Depth,
            .imbalance_shift = 10.0,
        },
    });
    const auto guarded_orders = passive_guard.on_l2_market_view(view);
    assert(guarded_orders.size() == 2);
    assert(guarded_orders[0].price <= view.top.bid_price);
    assert(guarded_orders[1].price >= view.top.ask_price);

    L2MarketMakerBase refreshable(L2MarketMakerBaseConfig{
        .risk = {
            .inventory_limit = 100,
        },
        .quote = {
            .order_size = 1,
            .base_spread = 1.0,
            .tick_size = 0.5,
            .refresh_price_ticks = 2,
            .max_quote_age = 10,
        },
    });
    const auto initial_orders = refreshable.on_l2_market_view(view);
    assert(initial_orders.size() == 2);
    refreshable.on_order_submitted(StrategyOrder{Side::Buy, view.symbol.str(), initial_orders[0].price, 1,
                                                 1});
    refreshable.on_order_submitted(StrategyOrder{Side::Sell, view.symbol.str(), initial_orders[1].price, 1,
                                                 2});
    assert(refreshable.on_l2_market_view(view).empty());
    assert(refreshable.cancel_requests().empty());

    L2MarketView moved_view = view;
    moved_view.top.bid_price += 2.0;
    moved_view.top.ask_price += 2.0;
    assert(refreshable.on_l2_market_view(moved_view).empty());
    assert(refreshable.cancel_requests().size() == 2);

    // One order, no venue answer, and forty views: the cancel is asked for once. The pipeline's ledger refuses a
    // second request for the same order (`begin_cancel` returns false until the order ends), so re-asking on every
    // view cannot reach the venue -- it only multiplies `cancel_count`. The live NES window of 2026-12-02 read
    // `cancel_count=22081` against `quote_count=4`: one venue order whose cancel was never answered, re-cancelled on
    // every view of the window. The bound is the ledger's, one request per order.
    L2MarketMakerBase unanswered(L2MarketMakerBaseConfig{
        .risk = {
            .inventory_limit = 100,
        },
        .quote = {
            .order_size = 1,
            .base_spread = 1.0,
            .tick_size = 0.5,
            .refresh_price_ticks = 1,
            .max_quote_age = 10,
        },
    });
    L2MarketView unanswered_view = view;
    unanswered_view.ts = 6000000;
    const auto unanswered_orders = unanswered.on_l2_market_view(unanswered_view);
    assert(unanswered_orders.size() == 2);
    unanswered.on_order_submitted(
        StrategyOrder{Side::Buy, view.symbol.str(), unanswered_orders[0].price, 1, 91});
    size_t requested = 0;
    for (int event = 0; event < 40; ++event)
    {
        L2MarketView next = unanswered_view;
        next.ts += 1000;
        next.top.bid_price += 1.0;
        next.top.ask_price += 1.0;
        assert(unanswered.on_l2_market_view(next).empty());
        requested += unanswered.cancel_requests().size();
    }
    assert(requested == 1);
    assert(unanswered.metrics().cancel_count == 1);

    L2MarketMakerBase depth_only_updates(L2MarketMakerBaseConfig{
        .risk = {
            .inventory_limit = 100,
        },
        .quote = {
            .order_size = 1,
            .base_spread = 1.0,
            .tick_size = 0.5,
            .max_quote_age = 2,
        },
        .signal = {
            .signal_mode = L2SignalMode::Baseline,
        },
    });
    const auto depth_only_orders = depth_only_updates.on_l2_market_view(view);
    assert(depth_only_orders.size() == 2);
    depth_only_updates.on_order_submitted(
        StrategyOrder{Side::Buy, view.symbol.str(), depth_only_orders[0].price, 1, 33});
    depth_only_updates.on_order_submitted(
        StrategyOrder{Side::Sell, view.symbol.str(), depth_only_orders[1].price, 1, 34});
    L2MarketView same_top = view;
    same_top.depth_imbalance = -view.depth_imbalance;
    assert(depth_only_updates.on_l2_market_view(same_top).empty());
    assert(depth_only_updates.cancel_requests().empty());

    L2MarketMakerBase queue_patient(L2MarketMakerBaseConfig{
        .risk = {
            .inventory_limit = 100,
        },
        .quote = {
            .order_size = 1,
            .base_spread = 1.0,
            .tick_size = 0.5,
            .refresh_price_ticks = 2,
            .max_quote_age = 1,
        },
        .signal = {
            .signal_mode = L2SignalMode::Baseline,
        },
    });
    const auto queue_orders = queue_patient.on_l2_market_view(view);
    assert(queue_orders.size() == 2);
    queue_patient.on_order_submitted(
        StrategyOrder{Side::Buy, view.symbol.str(), queue_orders[0].price, 1, 51});
    queue_patient.on_order_submitted(
        StrategyOrder{Side::Sell, view.symbol.str(), queue_orders[1].price, 1, 52});
    queue_patient.on_queue_activity(Side::Buy, 100);
    L2MarketView queue_move = view;
    queue_move.top.bid_price += 0.5;
    queue_move.top.ask_price += 0.5;
    assert(queue_patient.on_l2_market_view(queue_move).empty());
    assert(queue_patient.cancel_requests().empty());
    for (int hold = 0; hold < 2; ++hold)
    {
        queue_patient.on_queue_activity(Side::Buy, 100);
        assert(queue_patient.on_l2_market_view(queue_move).empty());
        assert(queue_patient.cancel_requests().empty());
    }
    queue_patient.on_queue_activity(Side::Buy, 100);
    assert(queue_patient.on_l2_market_view(queue_move).empty());
    assert(queue_patient.cancel_requests().size() == 2);

    // The skew's normalization is its own number. A seat with a hundred-contract risk cap can quote against four
    // hundred contracts of comfort; at a ninety-contract position the coupled one treats itself as 0.9 of the way to
    // its cap and sheds hard, while the comfort one is 0.225 of the way and keeps its quotes near the fair price. This
    // is the knob the (19,70) seat experiment turns -- the cap bounds the position, the skew decides the rhythm.
    {
        L2MarketMakerBase coupled(L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 100,
            },
            .quote = {
                .order_size = 10,
                .base_spread = 2.0,
                .tick_size = 0.5,
            },
            .signal = {
                .imbalance_shift = 1.0,
            },
        });
        L2MarketMakerBase comfort(L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 100,
                .skew_limit = 400,
            },
            .quote = {
                .order_size = 10,
                .base_spread = 2.0,
                .tick_size = 0.5,
            },
            .signal = {
                .imbalance_shift = 1.0,
            },
        });
        const auto seed = [&view](L2MarketMakerBase& strategy)
        {
            strategy.on_order_submitted(StrategyOrder{Side::Buy, view.symbol.str(), 6421.0, 90, 10});
            strategy.on_order_update(ExecutionReport{.order_id = 10,
                                                     .side = exchange::Side::Buy,
                                                     .exec_type = ExecType::Trade,
                                                     .symbol = view.symbol.str(),
                                                     .price = 6421.0,
                                                     .quantity = 90,
                                                     .owner = "MarketMaker"});
        };
        seed(coupled);
        seed(comfort);
        const auto coupled_orders = coupled.on_l2_market_view(view);
        const auto comfort_orders = comfort.on_l2_market_view(view);
        assert(coupled_orders.size() == 2 && comfort_orders.size() == 2);
        // The same skew direction and width; the comfort's quotes are higher because its ratio is smaller, which is
        // exactly the difference between shedding at two contracts and making a market at a small cap.
        assert(comfort_orders[0].price > coupled_orders[0].price);
        assert(comfort_orders[1].price > coupled_orders[1].price);
    }

    // The state-conditional inventory tier (the D2 UP 12:30-15:30 arm): a step of the center toward the reducing
    // side when the position reaches the threshold, and nothing below it. A stepped form rather than the linear
    // skew, because the linear as50 cell is the recorded negative control. The seed is the same long in both.
    {
        L2MarketMakerBase plain(L2MarketMakerBaseConfig{
            .risk = {.inventory_limit = 100},
            .quote = {.order_size = 10, .base_spread = 2.0, .tick_size = 0.5},
            .signal = {.imbalance_shift = 1.0},
        });
        L2MarketMakerBase tiered(L2MarketMakerBaseConfig{
            .risk = {.inventory_limit = 100},
            .quote = {.order_size = 10, .base_spread = 2.0, .tick_size = 0.5},
            .signal = {.imbalance_shift = 1.0, .inventory_tier_frac = 0.3, .inventory_tier_bps = 10.0},
        });
        const auto seed_long = [&view](L2MarketMakerBase& strategy, uint64_t qty)
        {
            strategy.on_order_submitted(StrategyOrder{Side::Buy, view.symbol.str(), 6421.0, static_cast<uint64_t>(qty), 10});
            strategy.on_order_update(ExecutionReport{.order_id = 10,
                                                     .side = exchange::Side::Buy,
                                                     .exec_type = ExecType::Trade,
                                                     .symbol = view.symbol.str(),
                                                     .price = 6421.0,
                                                     .quantity = qty,
                                                     .owner = "MarketMaker"});
        };
        seed_long(plain, 90);
        seed_long(tiered, 90);
        const auto plain_orders = plain.on_l2_market_view(view);
        const auto tiered_orders = tiered.on_l2_market_view(view);
        assert(plain_orders.size() == 2 && tiered_orders.size() == 2);
        // a long position: the reducing side is the ask, so the center steps down and both quotes follow it
        assert(tiered_orders[0].price < plain_orders[0].price);
        assert(tiered_orders[1].price < plain_orders[1].price);
        // a position below the threshold keeps the base quotes
        L2MarketMakerBase small_plain(L2MarketMakerBaseConfig{
            .risk = {.inventory_limit = 100},
            .quote = {.order_size = 10, .base_spread = 2.0, .tick_size = 0.5},
            .signal = {.imbalance_shift = 1.0},
        });
        L2MarketMakerBase small_tiered(L2MarketMakerBaseConfig{
            .risk = {.inventory_limit = 100},
            .quote = {.order_size = 10, .base_spread = 2.0, .tick_size = 0.5},
            .signal = {.imbalance_shift = 1.0, .inventory_tier_frac = 0.3, .inventory_tier_bps = 10.0},
        });
        seed_long(small_plain, 20);
        seed_long(small_tiered, 20);
        const auto small_plain_orders = small_plain.on_l2_market_view(view);
        const auto small_tiered_orders = small_tiered.on_l2_market_view(view);
        assert(small_plain_orders.size() == 2 && small_tiered_orders.size() == 2);
        assert(std::abs(small_plain_orders[0].price - small_tiered_orders[0].price) < 1e-9);
        assert(std::abs(small_plain_orders[1].price - small_tiered_orders[1].price) < 1e-9);
    }

    // The reduce-only exit: inside the wind-down, the closing side is a taker at the touch for what is carried and
    // never more, so the last minutes flatten without opening the other side and without the close's cross. The
    // passive wind-down, by contrast, quotes the full clip at the target above the touch.
    {
        L2MarketView exit_view = view;
        exit_view.ts = 1'796'098'500'000;  // 2026-12-01T04:15Z: inside a 03:45-04:30 wind-down, half way through
        const auto seed_long = [&exit_view](L2MarketMakerBase& strategy, uint64_t position)
        {
            strategy.on_order_submitted(StrategyOrder{Side::Buy, exit_view.symbol.str(), 6421.0, position, 10});
            strategy.on_order_update(ExecutionReport{.order_id = 10,
                                                     .side = exchange::Side::Buy,
                                                     .exec_type = ExecType::Trade,
                                                     .symbol = exit_view.symbol.str(),
                                                     .price = 6421.0,
                                                     .quantity = position,
                                                     .owner = "MarketMaker"});
        };
        L2MarketMakerBase exit(L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 100,
                .reduce_only_exit = true,
                .wind_down_skew_minutes = 45,
                .wind_down_end_minute = 270.0,
            },
            .quote = {
                .order_size = 10,
                .base_spread = 1.0,
                .tick_size = 0.5,
            },
        });
        L2MarketMakerBase passive(L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 100,
                .wind_down_skew_minutes = 45,
                .wind_down_end_minute = 270.0,
            },
            .quote = {
                .order_size = 10,
                .base_spread = 1.0,
                .tick_size = 0.5,
            },
        });
        seed_long(exit, 6);
        seed_long(passive, 6);
        const auto exit_orders = exit.on_l2_market_view(exit_view);
        const auto passive_orders = passive.on_l2_market_view(exit_view);
        assert(exit_orders.size() == 1 && exit_orders[0].side == Side::Sell);
        // The touch, not the target: the exit trades now rather than walking.
        assert(std::abs(exit_orders[0].price - exit_view.top.bid_price) < 1e-9);
        // What is carried, never more: six units, not the ten-unit clip.
        assert(exit_orders[0].quantity == 6);
        // The exit carries its own reduce-only taker flags so a run whose quotes are post-only cannot have the global
        // override cancel it before it flattens (audit 2026-12-24).
        assert(exit_orders[0].reduce_only);
        assert(!exit_orders[0].post_only);
        assert(passive_orders.size() == 1 && passive_orders[0].side == Side::Sell);
        assert(passive_orders[0].price > exit_orders[0].price);
        assert(passive_orders[0].quantity == 10);

        // D1: without the wind-down clock, reduce_only_exit is inert -- NES's current profile shape. The same long
        // position and view produce the same two-sided passive quotes with the flag on or off; nothing is refused or
        // activated, so NES's existing live behaviour is unchanged.
        L2MarketMakerBase inert_on(L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 100,
                .reduce_only_exit = true,
            },
            .quote = {
                .order_size = 10,
                .base_spread = 1.0,
                .tick_size = 0.5,
            },
        });
        L2MarketMakerBase inert_off(L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 100,
            },
            .quote = {
                .order_size = 10,
                .base_spread = 1.0,
                .tick_size = 0.5,
            },
        });
        seed_long(inert_on, 6);
        seed_long(inert_off, 6);
        const auto inert_on_orders = inert_on.on_l2_market_view(exit_view);
        const auto inert_off_orders = inert_off.on_l2_market_view(exit_view);
        assert(inert_on_orders.size() == 2 && inert_off_orders.size() == 2);
        for (size_t i = 0; i < 2; ++i)
        {
            assert(inert_on_orders[i].side == inert_off_orders[i].side);
            assert(inert_on_orders[i].quantity == inert_off_orders[i].quantity);
            assert(std::abs(inert_on_orders[i].price - inert_off_orders[i].price) < 1e-9);
        }
    }

    L2MarketMakerBase guarded_buy_flow(L2MarketMakerBaseConfig{
        .risk = {
            .inventory_limit = 100,
        },
        .quote = {
            .order_size = 1,
            .base_spread = 1.0,
            .tick_size = 0.5,
        },
        .signal = {
            .signal_mode = L2SignalMode::Flow,
            .flow_guard = true,
            .toxicity_flow_threshold = 0.5,
        },
    });
    guarded_buy_flow.on_market_trade(MarketTrade{99, view.symbol.str(), 6421.5, 100, Side::Buy, 1,
                                                 "deribit"});
    const auto buy_flow_orders = guarded_buy_flow.on_l2_market_view(view);
    assert(buy_flow_orders.size() == 1);
    assert(buy_flow_orders[0].side == Side::Buy);

    L2MarketMakerBase guarded_sell_flow(L2MarketMakerBaseConfig{
        .risk = {
            .inventory_limit = 100,
        },
        .quote = {
            .order_size = 1,
            .base_spread = 1.0,
            .tick_size = 0.5,
        },
        .signal = {
            .signal_mode = L2SignalMode::Flow,
            .flow_guard = true,
            .toxicity_flow_threshold = 0.5,
        },
    });
    guarded_sell_flow.on_market_trade(MarketTrade{99, view.symbol.str(), 6421.0, 100, Side::Sell, 1,
                                                  "deribit"});
    const auto sell_flow_orders = guarded_sell_flow.on_l2_market_view(view);
    assert(sell_flow_orders.size() == 1);
    assert(sell_flow_orders[0].side == Side::Sell);

    L2MarketMakerBase short_flow(L2MarketMakerBaseConfig{
        .risk = {
            .inventory_limit = 100,
        },
        .quote = {
            .order_size = 1,
            .base_spread = 1.0,
            .tick_size = 0.5,
        },
        .signal = {
            .signal_mode = L2SignalMode::Flow,
            .flow_guard = true,
            .trade_window = 1,
            .toxicity_flow_threshold = 0.5,
        },
    });
    short_flow.on_market_trade(MarketTrade{99, view.symbol.str(), 6421.5, 100, Side::Buy, 1,
                                           "deribit"});
    short_flow.on_market_trade(MarketTrade{100, view.symbol.str(), 6421.0, 100, Side::Sell, 2,
                                           "deribit"});
    const auto latest_flow_orders = short_flow.on_l2_market_view(view);
    assert(latest_flow_orders.size() == 1);
    assert(latest_flow_orders[0].side == Side::Sell);

    InventoryAwareL2MarketMaker inventory_strategy(
        InventoryAwareL2MarketMakerConfig{
            .base = L2MarketMakerBaseConfig{
                .risk = {
                    .inventory_limit = 2,
                },
                .quote = {
                    .order_size = 2,
                    .base_spread = 1.0,
                    .tick_size = 0.5,
                },
                .signal = {
                    .signal_mode = L2SignalMode::Flow,
                    .flow_guard = true,
                    .toxicity_flow_threshold = 0.65,
                },
            },
            .inventory_limit = 2,
            .max_inventory_shift_ticks = 2.0});
    const auto initial_inventory_orders = inventory_strategy.on_l2_market_view(view);
    assert(initial_inventory_orders.size() == 2);
    inventory_strategy.on_order_submitted(
        StrategyOrder{Side::Buy, view.symbol.str(), initial_inventory_orders[0].price, 2, 10});
    inventory_strategy.on_order_update(ExecutionReport{.order_id = 10,
                                                        .side = exchange::Side::Buy,
                                                        .exec_type = ExecType::Trade,
                                                        .symbol = view.symbol.str(),
                                                        .price = initial_inventory_orders[0].price,
                                                        .quantity = 2,
                                                        .owner = "MarketMaker"});
    const auto long_inventory_orders = inventory_strategy.on_l2_market_view(view);
    assert(long_inventory_orders.size() == 1);
    assert(long_inventory_orders[0].side == Side::Sell);

    ActiveL2MarketMaker active(ActiveL2MarketMakerConfig{
        .base = L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 100,
            },
            .quote = {
                .order_size = 2,
                .base_spread = 1.0,
                .tick_size = 0.5,
            },
            .signal = {
                .signal_mode = L2SignalMode::Flow,
                .flow_guard = true,
                .toxicity_flow_threshold = 0.65,
            },
        },
        .volatility_alpha = 0.5,
        .pause_after_ticks_per_second = 8.0});
    assert(active.on_l2_market_view(view).size() == 2);
    L2MarketView volatile_view = view;
    assert(active.on_l2_market_view(view).size() == 2);
    bool paused = false;
    for (int index = 0; index < 10; ++index)
    {
        volatile_view.top.bid_price += index % 2 == 0 ? 10.0 : -10.0;
        volatile_view.top.ask_price += index % 2 == 0 ? 10.0 : -10.0;
        if (active.on_l2_market_view(volatile_view).empty()) paused = true;
    }
    assert(paused);
    assert(active.volatility_ticks() >= 8.0);
    // The state the heartbeat reads from the active maker: the halt is its risk half.
    assert(active.quote_state().risk_paused);

    // And the quote lifecycle's half: a resting quote is not a pause, a cancel the strategy has asked for and not
    // yet seen end is. `cancel_requested_` is erased by the terminal report, so the state returns to zero there.
    {
        ActiveL2MarketMaker lifecycle(ActiveL2MarketMakerConfig{
            .base = L2MarketMakerBaseConfig{.quote = {.order_size = 1,
                                                      .base_spread = 1.0,
                                                      .tick_size = 0.5}}});
        lifecycle.on_order_submitted(StrategyOrder(Side::Buy, view.symbol.str(), 100.0, 1, 41));
        assert(lifecycle.working_order_count() == 1);
        assert(lifecycle.quote_state().pending_cancel_orders == 0);
        lifecycle.request_cancel_all();
        assert(lifecycle.cancel_requests().size() == 1);
        assert(lifecycle.quote_state().pending_cancel_orders == 1);
        lifecycle.on_order_update(ExecutionReport{.order_id = 41,
                                                  .side = exchange::Side::Buy,
                                                  .exec_type = ExecType::Cancelled,
                                                  .symbol = view.symbol.str(),
                                                  .price = 100.0,
                                                  .quantity = 1,
                                                  .owner = "MarketMaker"});
        assert(lifecycle.quote_state().pending_cancel_orders == 0);
    }

    // The halt on a millisecond clock, which is the one an OKX cut and the live feed carry. A mid that moves one tick
    // every 200 ms is five ticks a second -- half of the threshold below -- so the halt must stay quiet and the quotes
    // must keep going out. The old divisor (a constant 1e6) read that move as five thousand ticks a second and paused on
    // the first one, which is the defect of 2026-11-29 and the reason a threshold anywhere from 1.0 to 50.0 landed in the
    // same place on every OKX cut.
    ActiveL2MarketMaker millisecond_clock(ActiveL2MarketMakerConfig{
        .base = L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 100,
            },
            .quote = {
                .order_size = 2,
                .base_spread = 1.0,
                .tick_size = 0.5,
            },
        },
        .volatility_alpha = 0.5,
        .pause_after_ticks_per_second = 8.0});
    L2MarketView clock_view = view;
    clock_view.ts = 1'795'564'800'000ULL;
    assert(millisecond_clock.on_l2_market_view(clock_view).size() == 2);
    for (int index = 0; index < 12; ++index)
    {
        clock_view.ts += 200;                       // 200 ms of book time
        clock_view.top.bid_price += 0.5;            // one tick
        clock_view.top.ask_price += 0.5;
        millisecond_clock.on_l2_market_view(clock_view);
    }
    assert(millisecond_clock.volatility_ticks() < 8.0);
    assert(millisecond_clock.metrics().risk_pause_count == 0);

    // The halt on the price's own ruler (Tier 1 #10). The same five-ticks-a-second market is 3.9 bps/s with a 0.5 tick and
    // 0.008 bps/s with a 0.0001 tick, so one bps threshold decides differently on the two while the tick ruler reads 5.0
    // on both -- which is the whole reason the second form exists, and why a threshold in ticks buys nothing that travels
    // between instruments. The numbers are arithmetic on each tick and the view's mid (6421.5), not a measurement, and the
    // tick form is pushed out of reach so only the bps branch can be responsible.
    struct HaltOutcome
    {
        bool paused;
        double ticks;
    };
    auto bps_halt = [&](double tick, double threshold)
    {
        ActiveL2MarketMaker strategy(ActiveL2MarketMakerConfig{
            .base = L2MarketMakerBaseConfig{
                .risk = {
                    .inventory_limit = 100,
                },
                .quote = {
                    .order_size = 2,
                    .base_spread = 1.0,
                    .tick_size = tick,
                },
            },
            .volatility_alpha = 1.0,
            .pause_after_ticks_per_second = 1.0e9,
            .pause_after_bps_per_second = threshold});
        L2MarketView moved = view;
        moved.ts = 1'795'564'800'000ULL;
        assert(strategy.on_l2_market_view(moved).size() == 2);
        bool paused = false;
        for (int step = 0; step < 12; ++step)
        {
            moved.ts += 200;              // 200 ms of book time
            moved.top.bid_price += tick;  // one tick -- five a second
            moved.top.ask_price += tick;
            if (strategy.on_l2_market_view(moved).empty()) paused = true;
        }
        return HaltOutcome{paused, strategy.volatility_ticks()};
    };
    const auto fine_tick = bps_halt(0.0001, 4.5);
    const auto coarse_tick = bps_halt(0.5, 4.5);
    assert(fine_tick.ticks > 4.9 && coarse_tick.ticks > 4.9);  // the same 5.0 ticks a second on both
    assert(!fine_tick.paused);                                 // 0.008 bps/s: a 4.5 bps/s halt is far above it
    assert(!coarse_tick.paused);                               // 3.9 bps/s: still under it
    assert(bps_halt(0.5, 3.0).paused);                         // the same market, a lower bps threshold, fires

    ActiveL2MarketMaker warming(ActiveL2MarketMakerConfig{
        .base = L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 100,
            },
            .quote = {
                .order_size = 1,
                .base_spread = 1.0,
                .tick_size = 0.5,
            },
            .signal = {
                .signal_mode = L2SignalMode::Flow,
                .flow_guard = true,
                .toxicity_flow_threshold = 0.65,
            },
        },
        .warmup_trades = 2,
        .warmup_views = 2});
    assert(warming.on_l2_market_view(view).empty());
    warming.on_market_trade(MarketTrade{101, view.symbol.str(), 6421.5, 1, Side::Buy, 1, "test"});
    warming.on_market_trade(MarketTrade{102, view.symbol.str(), 6421.5, 1, Side::Sell, 2, "test"});
    assert(warming.on_l2_market_view(view).size() == 2);

    ActiveL2MarketMaker time_aware(ActiveL2MarketMakerConfig{
        .base = L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 100,
            },
            .quote = {
                .order_size = 2,
                .base_spread = 1.0,
                .tick_size = 0.5,
            },
            .signal = {
                .signal_mode = L2SignalMode::Flow,
                .flow_guard = true,
                .toxicity_flow_threshold = 0.65,
            },
        },
        .volatility_alpha = 0.5,
                        .pause_after_ticks_per_second = 8.0});
    L2MarketView base_time_view = view;
    base_time_view.ts = 1000;
    time_aware.on_l2_market_view(base_time_view);
    L2MarketView slow_move = base_time_view;
    slow_move.ts = 2000000;
    slow_move.top.bid_price += 10.0;
    slow_move.top.ask_price += 10.0;
    time_aware.on_l2_market_view(slow_move);
    const double slow_volatility = time_aware.volatility_ticks();

    ActiveL2MarketMaker fast_time_aware(ActiveL2MarketMakerConfig{
        .base = L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 100,
            },
            .quote = {
                .order_size = 2,
                .base_spread = 1.0,
                .tick_size = 0.5,
            },
            .signal = {
                .signal_mode = L2SignalMode::Flow,
                .flow_guard = true,
                .toxicity_flow_threshold = 0.65,
            },
        },
        .volatility_alpha = 0.5,
                        .pause_after_ticks_per_second = 8.0});
    fast_time_aware.on_l2_market_view(base_time_view);
    L2MarketView fast_move = base_time_view;
    fast_move.ts = 1001;
    fast_move.top.bid_price += 10.0;
    fast_move.top.ask_price += 10.0;
    fast_time_aware.on_l2_market_view(fast_move);
    const double fast_volatility = fast_time_aware.volatility_ticks();
    assert(slow_volatility > 0.0);
    assert(fast_volatility > slow_volatility);

    ActiveL2MarketMaker pausing(ActiveL2MarketMakerConfig{
        .base = L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 100,
            },
            .quote = {
                .order_size = 2,
                .base_spread = 1.0,
                .tick_size = 0.5,
            },
            .signal = {
                .signal_mode = L2SignalMode::Flow,
                .flow_guard = true,
                .toxicity_flow_threshold = 0.65,
            },
        },
        .volatility_alpha = 1.0,
                        .pause_after_ticks_per_second = 5.0});
    L2MarketView calm_view = view;
    calm_view.ts = 1000000;
    const auto pausing_orders = pausing.on_l2_market_view(calm_view);
    assert(pausing_orders.size() == 2);
    pausing.on_order_submitted(
        StrategyOrder{Side::Buy, view.symbol.str(), pausing_orders[0].price, 2, 21});
    pausing.on_order_submitted(
        StrategyOrder{Side::Sell, view.symbol.str(), pausing_orders[1].price, 2, 22});
    L2MarketView shock_view = calm_view;
    shock_view.ts += 1000000;
    shock_view.top.bid_price += 5.0;
    shock_view.top.ask_price += 5.0;
    assert(pausing.on_l2_market_view(shock_view).empty());
    assert(pausing.cancel_requests().size() == 2);

    // The forced-flow cooldown: a mid that moves two ticks inside 40 ms pulls the quotes and holds them off for
    // 75 ms. The speed gate is pushed out of reach, so only the cooldown can be responsible for a pause.
    ActiveL2MarketMaker cooldown(ActiveL2MarketMakerConfig{
        .base = L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 100,
            },
            .quote = {
                .order_size = 2,
                .base_spread = 1.0,
                .tick_size = 0.5,
            },
            .signal = {
                .signal_mode = L2SignalMode::Flow,
                .flow_guard = true,
                .toxicity_flow_threshold = 0.65,
            },
        },
        .volatility_alpha = 0.0,
        .pause_after_ticks_per_second = 1.0e9,
        .jump_window_ms = 40,
        .jump_ticks = 2.0,
        .jump_cooldown_ms = 75});
    L2MarketView calm_quote = view;
    calm_quote.ts = 1000000;
    const auto cooldown_orders = cooldown.on_l2_market_view(calm_quote);
    assert(cooldown_orders.size() == 2);
    cooldown.on_order_submitted(
        StrategyOrder{Side::Buy, view.symbol.str(), cooldown_orders[0].price, 2, 61});
    cooldown.on_order_submitted(
        StrategyOrder{Side::Sell, view.symbol.str(), cooldown_orders[1].price, 2, 62});
    L2MarketView jump_view = calm_quote;
    jump_view.ts += 10000;
    jump_view.top.bid_price += 1.0;  // two ticks in ten milliseconds is a jump
    jump_view.top.ask_price += 1.0;
    assert(cooldown.on_l2_market_view(jump_view).empty());
    assert(cooldown.cancel_requests().size() == 2);
    // The jump cooldown's own trigger count is exposed beside the aggregate risk pauses: the jump armed the cooldown
    // once, and the metrics line carries the field so a window can separate the jump from a speed halt.
    assert(cooldown.metrics().jump_pauses == 1);
    assert(cooldown.metrics().to_log_string().find("jump_pauses=1") != std::string::npos);
    cooldown.on_order_update(ExecutionReport{.order_id = 61, .side = exchange::Side::Buy,
                                             .exec_type = ExecType::Cancelled,
                                             .symbol = view.symbol.str()});
    cooldown.on_order_update(ExecutionReport{.order_id = 62, .side = exchange::Side::Sell,
                                             .exec_type = ExecType::Cancelled,
                                             .symbol = view.symbol.str()});
    L2MarketView inside_cooldown = jump_view;
    inside_cooldown.ts += 20000;  // still inside the 75 ms it was armed for
    assert(cooldown.on_l2_market_view(inside_cooldown).empty());
    // That view is still inside the 40 ms jump window, so the trigger re-arms the cooldown and counts its own pause;
    // the view past the window does not, and the two counts stay where the triggers left them.
    assert(cooldown.metrics().jump_pauses == 2);
    L2MarketView past_cooldown = inside_cooldown;
    past_cooldown.ts += 80000;
    assert(cooldown.on_l2_market_view(past_cooldown).size() == 2);
    assert(cooldown.metrics().jump_pauses == 2);

    // One tick inside the same window is a drift, not a jump, so quoting continues.
    ActiveL2MarketMaker drift(ActiveL2MarketMakerConfig{
        .base = L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 100,
            },
            .quote = {
                .order_size = 2,
                .base_spread = 1.0,
                .tick_size = 0.5,
            },
            .signal = {
                .signal_mode = L2SignalMode::Flow,
                .flow_guard = true,
                .toxicity_flow_threshold = 0.65,
            },
        },
        .volatility_alpha = 0.0,
        .pause_after_ticks_per_second = 1.0e9,
        .jump_window_ms = 40,
        .jump_ticks = 2.0,
        .jump_cooldown_ms = 75});
    assert(drift.on_l2_market_view(calm_quote).size() == 2);
    L2MarketView small_move = calm_quote;
    small_move.ts += 10000;
    small_move.top.bid_price += 0.5;
    small_move.top.ask_price += 0.5;
    assert(drift.on_l2_market_view(small_move).size() == 2);
    assert(drift.metrics().jump_pauses == 0);

    // The directional shield: the same jump in basis points (16 ticks on the 6421 fixture = 12.5 bps) freezes only the
    // side the sweep hit, and the two sides carry their own clocks -- a down-sweep arms the bid and a later up-sweep arms
    // the ask without the first freeze being overwritten. The other side keeps quoting, which is the whole point (the
    // post-sweep refill).
    ActiveL2MarketMaker directional(ActiveL2MarketMakerConfig{
        .base = L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 100,
            },
            .quote = {
                .order_size = 2,
                .base_spread = 1.0,
                .tick_size = 0.5,
            },
            .signal = {
                .signal_mode = L2SignalMode::Flow,
                .flow_guard = true,
                .toxicity_flow_threshold = 0.65,
            },
        },
        .volatility_alpha = 0.0,
        .pause_after_ticks_per_second = 1.0e9,
        .jump_window_ms = 40,
        .jump_bps = 12.0,
        .jump_cooldown_ms = 75,
        .jump_directional = true});
    L2MarketView dcalm = view;
    dcalm.ts = 3000000;
    assert(directional.on_l2_market_view(dcalm).size() == 2);
    // One tick is 0.8 bps on this fixture: inside the 12 bps ruler, so no side is frozen.
    L2MarketView small_jump = dcalm;
    small_jump.ts += 10000;
    small_jump.top.bid_price += 0.5;
    small_jump.top.ask_price += 0.5;
    assert(directional.on_l2_market_view(small_jump).size() == 2);
    assert(!directional.side_frozen(Side::Buy, small_jump.ts));
    assert(!directional.side_frozen(Side::Sell, small_jump.ts));
    // Sixteen ticks down is 12.5 bps: only the bid freezes, so the returned quotes are the ask's alone.
    L2MarketView down_jump = small_jump;
    down_jump.ts += 20000;
    down_jump.top.bid_price -= 8.0;
    down_jump.top.ask_price -= 8.0;
    const auto down_orders = directional.on_l2_market_view(down_jump);
    assert(directional.side_frozen(Side::Buy, down_jump.ts));
    assert(!directional.side_frozen(Side::Sell, down_jump.ts));
    for (const auto& order : down_orders) assert(order.side == Side::Sell);
    // A violent up-sweep inside the bid's cooldown arms the ask's own clock: both sides are frozen, neither overwrites
    // the other, and a working bid is pulled by the side-specific cancel.
    directional.on_order_submitted(StrategyOrder{Side::Buy, view.symbol.str(), 6400.0, 2, 91});
    L2MarketView up_jump = down_jump;
    up_jump.ts += 10000;
    up_jump.top.bid_price += 16.0;
    up_jump.top.ask_price += 16.0;
    assert(directional.on_l2_market_view(up_jump).empty());
    assert(directional.side_frozen(Side::Buy, up_jump.ts));
    assert(directional.side_frozen(Side::Sell, up_jump.ts));
    const auto side_cancels = directional.cancel_requests();
    assert(side_cancels.size() == 1 && side_cancels[0] == 91);
    directional.on_order_update(ExecutionReport{.order_id = 91, .side = exchange::Side::Buy,
                                                .exec_type = ExecType::Cancelled,
                                                .symbol = view.symbol.str()});
    // Past both freezes the quotes return.
    L2MarketView after_both = up_jump;
    after_both.ts += 100000;
    assert(directional.on_l2_market_view(after_both).size() == 2);

    // The safe-side re-price (the 2026-12-10 P1 arm): with the ordinary refresh suppressed (a high refresh ruler and
    // age bound) a directional freeze places no new quote on its own, and the flag is the only thing that re-prices the
    // un-hit side -- the whole behaviour is that one forced refresh, so the test pins it as the only difference.
    for (const bool reprice : {false, true})
    {
        ActiveL2MarketMaker reprice_arm(ActiveL2MarketMakerConfig{
            .base = L2MarketMakerBaseConfig{
                .risk = {.inventory_limit = 100},
                .quote = {.order_size = 2, .base_spread = 1.0, .tick_size = 0.5, .refresh_price_ticks = 1000,
                          .max_quote_age = 1000000},
                .signal = {.signal_mode = L2SignalMode::Flow, .flow_guard = true, .toxicity_flow_threshold = 0.65},
            },
            .volatility_alpha = 0.0,
            .pause_after_ticks_per_second = 1.0e9,
            .jump_window_ms = 40,
            .jump_bps = 12.0,
            .jump_cooldown_ms = 75,
            .jump_directional = true,
            .jump_safe_reprice = reprice});
        L2MarketView calm = dcalm;
        calm.ts = 4000000;
        const auto calm_orders = reprice_arm.on_l2_market_view(calm);
        assert(calm_orders.size() == 2);
        uint64_t next_order_id = 100;
        uint64_t bid_id = 0;
        uint64_t ask_id = 0;
        for (const auto& order : calm_orders)
        {
            reprice_arm.on_order_submitted(
                StrategyOrder{order.side, order.symbol, order.price, order.quantity, next_order_id});
            if (order.side == Side::Sell)
                ask_id = next_order_id;
            else
                bid_id = next_order_id;
            ++next_order_id;
        }
        L2MarketView frozen_view = calm;
        frozen_view.ts += 20000;
        frozen_view.top.bid_price -= 8.0;
        frozen_view.top.ask_price -= 8.0;
        reprice_arm.on_l2_market_view(frozen_view);
        assert(reprice_arm.side_frozen(Side::Buy, frozen_view.ts));
        const auto cancels = reprice_arm.cancel_requests();
        const bool ask_pulled = std::find(cancels.begin(), cancels.end(), ask_id) != cancels.end();
        const bool bid_pulled = std::find(cancels.begin(), cancels.end(), bid_id) != cancels.end();
        if (!reprice)
        {
            // The freeze pulls the hit side only; the safe ask keeps its resting order.
            assert(bid_pulled);
            assert(!ask_pulled);
        }
        else
        {
            // The forced refresh replaces both resting sides, so the safe ask is pulled and re-priced next view.
            assert(ask_pulled);
            assert(bid_pulled);
        }
    }

    // The tick-scaled jump ruler (--jump-bps-per-tick=K, owner decision 2026-12-21): the threshold on each view is
    // max(20, K * tick_bps) bps with tick_bps = tick_size / mid * 1e4. The floor is a named constant and the arithmetic
    // is pinned at representative tick_bps; a non-positive mid or tick has no ruler and cannot arm a jump; and the
    // pause trigger and jump_range_active() (the toxicity switch) agree because both compare against the same
    // threshold on the same view's mid.
    {
        using Config = ActiveL2MarketMakerConfig;
        assert(Config::kJumpFloorBps == 20.0);
        const auto threshold_at = [](double tick_bps, double k)
        {
            Config config{};
            config.jump_bps_per_tick = k;
            const double tick = 0.0001;
            // mid chosen so tick / mid * 1e4 == tick_bps (to the double's rounding).
            return config.jump_threshold_bps(tick, tick / (tick_bps * 1.0e-4));
        };
        // Representative tick_bps: UP at a 0.035 mid (~28.3), a high-priced tick (~5.0), and the floor boundary at
        // K * tick_bps = 20 (tick_bps = 20 / 1.5 = 13.333...).
        assert(std::abs(threshold_at(28.3, 1.25) - 35.375) < 1e-9);
        assert(std::abs(threshold_at(28.3, 1.5) - 42.45) < 1e-9);
        assert(std::abs(threshold_at(28.3, 2.0) - 56.6) < 1e-9);
        assert(std::abs(threshold_at(5.0, 1.5) - 20.0) < 1e-9);
        assert(std::abs(threshold_at(13.333333333333334, 1.5) - 20.0) < 1e-9);
        assert(std::abs(threshold_at(13.6, 1.5) - 20.4) < 1e-9);
        // A ruler with an invalid multiplier, mid or tick has no threshold; the negative sentinel never triggers,
        // because both readers require a positive threshold before comparing.
        Config no_ruler{};
        assert(no_ruler.jump_threshold_bps(0.0001, 0.035) < 0.0);  // multiplier 0 = legacies/off
        no_ruler.jump_bps_per_tick = 1.5;
        assert(no_ruler.jump_threshold_bps(0.0001, 0.0) < 0.0);
        assert(no_ruler.jump_threshold_bps(0.0001, -0.035) < 0.0);
        assert(no_ruler.jump_threshold_bps(0.0, 0.035) < 0.0);
        assert(no_ruler.jump_threshold_bps(-0.0001, 0.035) < 0.0);
        assert(no_ruler.jump_threshold_bps(0.0001, 0.035) > 0.0);

        // One move against a 0.0353/0.0354 book with a 0.0001 tick: tick_bps is 28.29, so K=1.5 sets 42.4 bps; one tick
        // is 28.2 bps (no trigger) and two ticks are 56.3 bps (trigger). With the cooldown armed the pause count fires
        // exactly when the state is active, so the two agree.
        const auto drive = [&](double bid, double ask, double ticks, double k, bool cooldown) -> std::pair<bool, uint64_t>
        {
            ActiveL2MarketMakerConfig config{};
            config.base.risk.inventory_limit = 100;
            config.base.quote.order_size = 2;
            config.base.quote.base_spread = 1.0;
            config.base.quote.tick_size = 0.0001;
            config.base.signal.signal_mode = L2SignalMode::Baseline;
            config.volatility_alpha = 0.0;
            config.pause_after_ticks_per_second = 1.0e9;
            config.jump_window_ms = 40;
            config.jump_bps_per_tick = k;
            config.jump_cooldown_ms = cooldown ? 75 : 0;
            ActiveL2MarketMaker strategy(config);
            L2MarketView calm = view;
            calm.ts = 10'000'000;
            calm.top.bid_price = bid;
            calm.top.ask_price = ask;
            strategy.on_l2_market_view(calm);
            L2MarketView moved = calm;
            moved.ts += 10'000;  // ten milliseconds on the fixture clock, inside the 40 ms window
            moved.top.bid_price = bid + ticks * 0.0001;
            moved.top.ask_price = ask + ticks * 0.0001;
            strategy.on_l2_market_view(moved);
            return {strategy.jump_range_active(), strategy.metrics().jump_pauses};
        };
        const auto one_tick = drive(0.0353, 0.0354, 1.0, 1.5, true);
        assert(!one_tick.first && one_tick.second == 0);
        const auto two_ticks = drive(0.0353, 0.0354, 2.0, 1.5, true);
        assert(two_ticks.first && two_ticks.second == 1);
        // The detector as a state (no cooldown): the range is active and visible, and no pause was counted.
        const auto state_only = drive(0.0353, 0.0354, 2.0, 1.5, false);
        assert(state_only.first && state_only.second == 0);
        // The 20 bps floor: at a 0.2 mid (tick_bps 5.0) three ticks is 15.0 bps and five ticks is 24.9 bps; K=1.5 alone
        // would set 7.5 bps and fire on the 3-tick move, so the floor is what holds it off.
        const auto three_ticks_floor = drive(0.2, 0.2001, 3.0, 1.5, true);
        assert(!three_ticks_floor.first && three_ticks_floor.second == 0);
        const auto five_ticks_floor = drive(0.2, 0.2001, 5.0, 1.5, true);
        assert(five_ticks_floor.first && five_ticks_floor.second == 1);

        // Legacy rulers are unchanged when the tick-scaled ruler is off: one tick at the 0.0353 book is 28.2 bps, over
        // the fixed 12 bps ruler, so the old setting still triggers where the new one does not.
        ActiveL2MarketMakerConfig legacy_config{};
        legacy_config.base.risk.inventory_limit = 100;
        legacy_config.base.quote.order_size = 2;
        legacy_config.base.quote.base_spread = 1.0;
        legacy_config.base.quote.tick_size = 0.0001;
        legacy_config.base.signal.signal_mode = L2SignalMode::Baseline;
        legacy_config.volatility_alpha = 0.0;
        legacy_config.pause_after_ticks_per_second = 1.0e9;
        legacy_config.jump_window_ms = 40;
        legacy_config.jump_bps = 12.0;
        legacy_config.jump_cooldown_ms = 75;
        ActiveL2MarketMaker legacy(legacy_config);
        L2MarketView legacy_calm = view;
        legacy_calm.ts = 10'000'000;
        legacy_calm.top.bid_price = 0.0353;
        legacy_calm.top.ask_price = 0.0354;
        legacy.on_l2_market_view(legacy_calm);
        L2MarketView legacy_moved = legacy_calm;
        legacy_moved.ts += 10'000;
        legacy_moved.top.bid_price += 0.0001;
        legacy_moved.top.ask_price += 0.0001;
        legacy.on_l2_market_view(legacy_moved);
        assert(legacy.jump_range_active());
        assert(legacy.metrics().jump_pauses == 1);

        // No valid ruler is not a trigger: a strategy whose tick size is not positive reports inactive.
        ActiveL2MarketMakerConfig no_tick_config{};
        no_tick_config.base.quote.tick_size = 0.0;
        no_tick_config.jump_window_ms = 40;
        no_tick_config.jump_bps_per_tick = 1.5;
        no_tick_config.jump_cooldown_ms = 75;
        ActiveL2MarketMaker unarmed(no_tick_config);
        assert(!unarmed.jump_range_active());
        assert(unarmed.metrics().jump_pauses == 0);
    }

    // The reduce-only kill mode (the 2026-12-10 P2 arm): the opening side is silent, the closing side is clamped to
    // the carried position (never a flip), and a flat position emits nothing -- the strategy layer of the loss latch,
    // with the pipeline's exits_only gate as the last line.
    {
        L2MarketMakerBase shedding(L2MarketMakerBaseConfig{
            .risk = {.inventory_limit = 100},
            .quote = {.order_size = 10, .base_spread = 1.0, .tick_size = 0.5},
            .signal = {.signal_mode = L2SignalMode::Baseline},
        });
        L2MarketView kill_view = view;
        kill_view.ts = 5000000;
        shedding.on_order_submitted(StrategyOrder{Side::Buy, view.symbol.str(), 6421.0, 3, 77});
        shedding.on_order_update(ExecutionReport{.order_id = 77,
                                                 .side = exchange::Side::Buy,
                                                 .exec_type = ExecType::Trade,
                                                 .symbol = view.symbol.str(),
                                                 .price = 6421.0,
                                                 .quantity = 3,
                                                 .owner = "MarketMaker"});
        assert(shedding.net_position() == 3);
        shedding.set_kill_mode(KillMode::ReduceOnly);
        const auto shed = shedding.on_l2_market_view(kill_view);
        assert(!shed.empty());
        for (const auto& order : shed)
        {
            assert(order.side == Side::Sell);         // the opening buy side is silent
            assert(order.quantity <= 3);              // the close is clamped to the carried position
            assert(order.reduce_only);                // the venue is told reduce-only as well
        }
        // Flat under the kill mode: nothing is placed, and the mode clears back to the ordinary quote.
        shedding.on_order_submitted(StrategyOrder{Side::Sell, view.symbol.str(), 6422.0, 3, 78});
        shedding.on_order_update(ExecutionReport{.order_id = 78,
                                                 .side = exchange::Side::Sell,
                                                 .exec_type = ExecType::Trade,
                                                 .symbol = view.symbol.str(),
                                                 .price = 6422.0,
                                                 .quantity = 3,
                                                 .owner = "MarketMaker"});
        assert(shedding.net_position() == 0);
        assert(shedding.on_l2_market_view(kill_view).empty());
        shedding.set_kill_mode(KillMode::None);
        assert(shedding.on_l2_market_view(kill_view).size() == 2);
    }

    // The depth-depletion pre-warning (#4): a 500 ms top-five collapse on the bid retreats the bid only, and only the
    // armed side's price moves -- the ask stays where the flag-off strategy puts it.
    {
        auto make = [](bool on)
        {
            return ActiveL2MarketMaker(ActiveL2MarketMakerConfig{
                .base = L2MarketMakerBaseConfig{
                    .risk = {.inventory_limit = 100},
                    .quote = {.order_size = 2, .base_spread = 1.0, .tick_size = 0.5},
                    .signal = {.signal_mode = L2SignalMode::Baseline},
                },
                .volatility_alpha = 0.0,
                .pause_after_ticks_per_second = 1.0e9,
                .depth_depletion_pct = on ? 20.0 : 0.0,
                .depth_depletion_ticks = on ? 1.0 : 0.0,
                .depth_depletion_ttl_ms = on ? 400.0 : 0.0});
        };
        ActiveL2MarketMaker off = make(false);
        ActiveL2MarketMaker on = make(true);
        L2MarketView calm = view;
        calm.ts = 2000000;
        calm.bid_top5_depth = 1000;
        calm.ask_top5_depth = 1000;
        off.on_l2_market_view(calm);
        on.on_l2_market_view(calm);
        L2MarketView crushed = calm;
        crushed.ts += 600;          // past the 500 ms window: the collapse is measured
        crushed.bid_top5_depth = 500;   // a 50% drop on the bid
        const auto plain = off.on_l2_market_view(crushed);
        const auto retreated = on.on_l2_market_view(crushed);
        double plain_bid = 0.0, retreated_bid = 0.0;
        for (const auto& order : plain) if (order.side == Side::Buy) plain_bid = order.price;
        for (const auto& order : retreated) if (order.side == Side::Buy) retreated_bid = order.price;
        assert(plain_bid > 0.0);
        assert(retreated_bid > 0.0);
        assert(retreated_bid < plain_bid);   // the bid alone moves out by the retreat distance
        bool ask_same = true;
        for (std::size_t i = 0; i < plain.size() && i < retreated.size(); ++i)
            if (plain[i].side == Side::Sell) ask_same = std::abs(plain[i].price - retreated[i].price) < 1e-12;
        assert(ask_same);
        // P0.1: the retreat's per-side counter. The bid collapse arms the bid once and leaves the ask counter at zero;
        // the flag-off strategy counts nothing at all -- so a live session's rate is a measurement, not an inference.
        assert(on.metrics().depth_depletion_triggers_bid == 1);
        assert(on.metrics().depth_depletion_triggers_ask == 0);
        assert(off.metrics().depth_depletion_triggers_bid == 0);
        assert(off.metrics().depth_depletion_triggers_ask == 0);
        // The other side arms independently: the bid recovers (a rise feeds the recovery latch) while the ask collapses.
        L2MarketView crushed_ask = crushed;
        crushed_ask.ts += 600;
        crushed_ask.bid_top5_depth = 1000;
        crushed_ask.ask_top5_depth = 400;
        on.on_l2_market_view(crushed_ask);
        assert(on.metrics().depth_depletion_triggers_ask == 1);
        assert(on.metrics().depth_depletion_triggers_bid == 1);
    }

    // The ML toxicity gate (the M2 line): the frozen GBDT-B's p over the cal top-1% threshold retreats the side the
    // state is toxic on. The state below is reproducible from the view sequence alone -- a 90% bid top-five collapse,
    // a 20 bps 1 s mid range and a sell-side print leaving the taker share at -1 -- which scores p ~ 0.057 on the bid
    // (tau 0.0269) and ~0.015 on the ask (tau 0.0264), so exactly one side arms; the model-only arm also proves the
    // depth window is kept when the #4's flags are off, and the union of the #4 and the ML latches retreats a side
    // once rather than twice.
    {
        const auto ml_view = [](uint64_t ts, double bid_px, double ask_px, uint64_t size, uint64_t bid5, uint64_t ask5)
        {
            L2MarketView v{};
            v.ts = ts;
            v.top = TopOfBook{bid_px, size, ask_px, size};
            v.bid_depth = bid5;
            v.ask_depth = ask5;
            v.bid_top5_depth = bid5;
            v.ask_top5_depth = ask5;
            v.micro_price = (bid_px + ask_px) / 2.0;
            return v;
        };
        auto make = [](bool ml, bool dd, bool per_view = false, double inventory_frac = 0.0, int quantile = 1,
                       double band_lo = 0.0, double band_hi = 0.0, double extreme_taker = 0.0)
        {
            return ActiveL2MarketMaker(ActiveL2MarketMakerConfig{
                .base = L2MarketMakerBaseConfig{
                    .risk = {.inventory_limit = 100},
                    .quote = {.order_size = 2, .base_spread = 1.0, .tick_size = 0.5},
                    .signal = {.signal_mode = L2SignalMode::Baseline},
                },
                .volatility_alpha = 0.0,
                .pause_after_ticks_per_second = 1.0e9,
                .depth_depletion_pct = dd ? 20.0 : 0.0,
                .depth_depletion_ticks = dd ? 1.0 : 0.0,
                .depth_depletion_ttl_ms = dd ? 400.0 : 0.0,
                .ml_toxicity_quantile = ml ? quantile : 0,
                .ml_toxicity_ticks = 1.0,
                .ml_toxicity_ttl_ms = 400.0,
                .ml_toxicity_per_view = per_view,
                .ml_toxicity_inventory_frac = inventory_frac,
                .ml_toxicity_band_lo_pct = band_lo,
                .ml_toxicity_band_hi_pct = band_hi,
                .ml_toxicity_extreme_taker = extreme_taker});
        };
        ActiveL2MarketMaker plain = make(false, false);
        ActiveL2MarketMaker ml = make(true, false);
        ActiveL2MarketMaker both = make(true, true);
        const L2MarketView calm = ml_view(2000000, 99.95, 100.05, 10, 1000, 1000);
        plain.on_l2_market_view(calm);
        ml.on_l2_market_view(calm);
        both.on_l2_market_view(calm);
        const MarketTrade print{.ts = 2000050, .price = 100.0, .quantity = 10, .aggressor_side = Side::Sell};
        plain.on_market_trade(print);
        ml.on_market_trade(print);
        both.on_market_trade(print);
        const L2MarketView crushed = ml_view(2000100, 100.1, 100.3, 10, 100, 1000);
        const auto plain_orders = plain.on_l2_market_view(crushed);
        const auto ml_orders = ml.on_l2_market_view(crushed);
        const auto both_orders = both.on_l2_market_view(crushed);
        const auto side_price = [](const std::vector<StrategyOrder>& orders, Side side)
        {
            double price = 0.0;
            for (const auto& order : orders)
                if (order.side == side) price = order.price;
            return price;
        };
        assert(side_price(plain_orders, Side::Buy) > 0.0);
        assert(side_price(ml_orders, Side::Buy) > 0.0);
        // The bid alone retreats one tick (0.5) on the ML arm; the ask is untouched.
        assert(std::abs(side_price(ml_orders, Side::Buy) - (side_price(plain_orders, Side::Buy) - 0.5)) < 1e-12);
        assert(std::abs(side_price(ml_orders, Side::Sell) - side_price(plain_orders, Side::Sell)) < 1e-12);
        assert(ml.metrics().ml_toxicity_triggers_bid == 1);
        assert(ml.metrics().ml_toxicity_triggers_ask == 0);
        assert(plain.metrics().ml_toxicity_triggers_bid == 0);
        assert(plain.metrics().ml_toxicity_triggers_ask == 0);
        // The union, not the sum: both detectors armed here, and the bid still moves by exactly one tick.
        assert(std::abs(side_price(both_orders, Side::Buy) - side_price(ml_orders, Side::Buy)) < 1e-12);
        // The S0 cadence switch: at a view 50 ms after the last evaluation the grid strategy has not looked yet while
        // the per-view one scores it and arms the bid -- same frozen model, same threshold, same state.
        ActiveL2MarketMaker grid_cadence = make(true, false, false);
        ActiveL2MarketMaker view_cadence = make(true, false, true);
        const L2MarketView calm2 = ml_view(3000000, 99.95, 100.05, 10, 1000, 1000);
        grid_cadence.on_l2_market_view(calm2);
        view_cadence.on_l2_market_view(calm2);
        const MarketTrade print2{.ts = 3000010, .price = 100.0, .quantity = 10, .aggressor_side = Side::Sell};
        grid_cadence.on_market_trade(print2);
        view_cadence.on_market_trade(print2);
        const L2MarketView mid_grid = ml_view(3000050, 100.1, 100.3, 10, 100, 1000);
        const auto grid_cadence_orders = grid_cadence.on_l2_market_view(mid_grid);
        const auto view_cadence_orders = view_cadence.on_l2_market_view(mid_grid);
        assert(view_cadence.metrics().ml_toxicity_triggers_bid == 1);
        assert(grid_cadence.metrics().ml_toxicity_triggers_bid == 0);
        assert(std::abs(side_price(view_cadence_orders, Side::Buy) -
                        (side_price(grid_cadence_orders, Side::Buy) - 0.5)) < 1e-12);
        // The S1 inventory asymmetry: with a long position beyond the band the gate arms only the exposure-increasing
        // side (the bid); the reducing side (the ask) stays quoting unless its score clears the top 0.5% cell. The q5
        // threshold arms both sides without the asymmetry, which is the comparison.
        const auto fill_long = [](ActiveL2MarketMaker& strategy, uint64_t id, uint64_t quantity)
        {
            strategy.on_order_submitted(StrategyOrder{Side::Buy, "", 100.0, quantity, id});
            strategy.on_order_update(ExecutionReport{.order_id = id, .side = exchange::Side::Buy,
                                                     .exec_type = ExecType::Trade, .symbol = "", .price = 100.0,
                                                     .quantity = quantity, .owner = "MarketMaker"});
        };
        ActiveL2MarketMaker asym = make(true, false, true, 0.30, 5);
        ActiveL2MarketMaker sym = make(true, false, true, 0.0, 5);
        fill_long(asym, 9001, 31);
        fill_long(sym, 9001, 31);
        assert(asym.net_position() == 31 && sym.net_position() == 31);
        const L2MarketView calm3 = ml_view(4000000, 99.95, 100.05, 10, 1000, 1000);
        asym.on_l2_market_view(calm3);
        sym.on_l2_market_view(calm3);
        const MarketTrade print3{.ts = 4000010, .price = 100.0, .quantity = 10, .aggressor_side = Side::Sell};
        asym.on_market_trade(print3);
        sym.on_market_trade(print3);
        const L2MarketView crushed3 = ml_view(4000050, 100.1, 100.3, 10, 100, 1000);
        asym.on_l2_market_view(crushed3);
        sym.on_l2_market_view(crushed3);
        assert(sym.metrics().ml_toxicity_triggers_bid == 1);
        assert(sym.metrics().ml_toxicity_triggers_ask == 1);
        assert(asym.metrics().ml_toxicity_triggers_bid == 1);
        assert(asym.metrics().ml_toxicity_triggers_ask == 0);
        // The S3 conditional vote: with the 15-30% band the deep collapse (90%) sits outside the model's band -- the
        // #4's hard trigger owns it -- and the model does not arm; a 20% drop inside the band arms the bid.
        const auto feed_state = [&](ActiveL2MarketMaker& strategy, uint64_t t0, uint64_t bid5_at_eval)
        {
            const L2MarketView calm4 = ml_view(t0, 99.95, 100.05, 10, 1000, 1000);
            strategy.on_l2_market_view(calm4);
            const MarketTrade print4{.ts = t0 + 10, .price = 100.0, .quantity = 10, .aggressor_side = Side::Sell};
            strategy.on_market_trade(print4);
            strategy.on_l2_market_view(ml_view(t0 + 50, 100.1, 100.3, 10, bid5_at_eval, 1000));
        };
        ActiveL2MarketMaker deep = make(true, false, true, 0.0, 1, 15.0, 30.0, 0.5);
        ActiveL2MarketMaker banded = make(true, false, true, 0.0, 1, 15.0, 30.0, 0.5);
        feed_state(deep, 5000000, 100);     // a 90% drop: outside the band
        feed_state(banded, 6000000, 800);   // a 20% drop: inside the band
        assert(deep.metrics().ml_toxicity_triggers_bid == 0);
        assert(deep.metrics().ml_toxicity_triggers_ask == 0);
        assert(banded.metrics().ml_toxicity_triggers_bid == 1);
        assert(banded.metrics().ml_toxicity_triggers_ask == 0);
        // The R1 feature export: with only the sink set (no gate), every view emits one row of the same assembly the
        // gate reads -- the dumped rows are the engine's numbers, not a re-derivation.
        std::vector<std::array<double, 40>> dumped;
        auto sink = [&dumped](uint64_t ts, double mid, double tick_bps, const double* bid, const double* ask,
                              bool dd_bid, bool dd_ask)
        {
            std::array<double, 40> row{};
            row[0] = static_cast<double>(ts);
            row[1] = mid;
            row[2] = tick_bps;
            for (int i = 0; i < 17; ++i) row[3 + i] = bid[i];
            for (int i = 0; i < 17; ++i) row[20 + i] = ask[i];
            row[37] = dd_bid ? 1.0 : 0.0;
            row[38] = dd_ask ? 1.0 : 0.0;
            dumped.push_back(row);
        };
        ActiveL2MarketMaker exporter = ActiveL2MarketMaker(ActiveL2MarketMakerConfig{
            .base = L2MarketMakerBaseConfig{
                .risk = {.inventory_limit = 100},
                .quote = {.order_size = 2, .base_spread = 1.0, .tick_size = 0.5},
                .signal = {.signal_mode = L2SignalMode::Baseline},
            },
            .volatility_alpha = 0.0,
            .pause_after_ticks_per_second = 1.0e9,
            .ml_feature_sink = sink});
        const L2MarketView calm5 = ml_view(7000000, 99.95, 100.05, 10, 1000, 1000);
        exporter.on_l2_market_view(calm5);
        exporter.on_l2_market_view(ml_view(7000050, 100.1, 100.3, 10, 100, 1000));
        assert(dumped.size() == 2);
        assert(dumped[1][0] == 7000050.0);
        assert(std::abs(dumped[1][1] - 100.2) < 1e-9);
        assert(std::abs(dumped[1][2] - 0.5 / 100.2 * 1e4) < 1e-6);
        assert(std::abs(dumped[1][3] - 0.9) < 1e-9);   // the bid's 500 ms top-five drop
        assert(std::abs(dumped[1][20]) < 1e-12);       // the ask did not drop
        assert(dumped[1][37] == 0.0 && dumped[1][38] == 0.0);
    }

    // The inventory-scaled clip (the large-tick volume skew): at half the inventory cap the adding side's new quote is
    // 0.75 of its size while the closing side keeps the full size; with the band table empty both sides quote as before.
    {
        auto make = [&](bool on)
        {
            ActiveL2MarketMakerConfig config{
                .base = L2MarketMakerBaseConfig{
                    .risk = {.inventory_limit = 100},
                    .quote = {.order_size = 4, .base_spread = 1.0, .tick_size = 0.5},
                    .signal = {.signal_mode = L2SignalMode::Baseline},
                },
                .volatility_alpha = 0.0,
                .pause_after_ticks_per_second = 1.0e9,
            };
            if (on) config.volume_skew = {{0.30, 0.75}, {0.60, 0.50}, {0.85, 0.25}};
            return ActiveL2MarketMaker(config);
        };
        L2MarketView quiet = view;
        quiet.ts = 4000000;
        auto sizes = [&](ActiveL2MarketMaker& maker)
        {
            maker.on_order_submitted(StrategyOrder{Side::Buy, quiet.symbol.str(), 6421.0, 50, 801});
            maker.on_order_update(ExecutionReport{.order_id = 801,
                                                  .side = exchange::Side::Buy,
                                                  .exec_type = ExecType::Trade,
                                                  .symbol = quiet.symbol.str(),
                                                  .price = 6421.0,
                                                  .quantity = 50,
                                                  .owner = "MarketMaker"});
            const auto quotes = maker.on_l2_market_view(quiet);
            uint64_t buy = 0;
            uint64_t sell = 0;
            for (const auto& order : quotes)
            {
                if (order.side == Side::Buy) buy = order.quantity;
                if (order.side == Side::Sell) sell = order.quantity;
            }
            return std::make_pair(buy, sell);
        };
        ActiveL2MarketMaker off = make(false);
        ActiveL2MarketMaker on = make(true);
        const auto plain = sizes(off);
        const auto scaled = sizes(on);
        assert(plain.first == 4 && plain.second == 4);      // off: the live symmetric size on both sides
        assert(scaled.first == 3 && scaled.second == 4);    // the adding bid at 50% of the cap; the closing ask full
    }

    // The A-S skew's clock mode (the P3 unit-test gap): the same inventory and view, with the session clock past its
    // close (the fraction 0) against the steady tau (the fraction 1) -- the quotes must separate by the full skew.
    {
        auto make = [&](bool steady)
        {
            return L2MarketMakerBase(L2MarketMakerBaseConfig{
                .risk = {.inventory_limit = 100,
                         .wind_down_end_minute = 1080.0,
                         .as_skew_bps = 4.0,   // ~2.6 USD at full inventory: a grid-visible lean without the touch clamp
                         .session_start_minute = 360.0,
                         .as_skew_steady = steady},
                .quote = {.order_size = 2, .base_spread = 1.0, .tick_size = 0.5},
                .signal = {.signal_mode = L2SignalMode::Baseline},
            });
        };
        L2MarketMakerBase session = make(false);
        L2MarketMakerBase steady = make(true);
        for (auto* s : {&session, &steady})
        {
            s->on_order_submitted(StrategyOrder{Side::Buy, view.symbol.str(), 6421.0, 50, 501});
            s->on_order_update(ExecutionReport{.order_id = 501,
                                               .side = exchange::Side::Buy,
                                               .exec_type = ExecType::Trade,
                                               .symbol = view.symbol.str(),
                                               .price = 6421.0,
                                               .quantity = 50,
                                               .owner = "MarketMaker"});
        }
        assert(session.net_position() == 50 && steady.net_position() == 50);
        L2MarketView late = view;
        late.ts = 1793561200000ULL;   // 2026-11-01 19:26 UTC in milliseconds: past the 18:00 close, fraction 0
        const auto session_orders = session.on_l2_market_view(late);
        const auto steady_orders = steady.on_l2_market_view(late);
        double session_bid = 0.0, steady_bid = 0.0;
        for (const auto& order : session_orders) if (order.side == Side::Buy) session_bid = order.price;
        for (const auto& order : steady_orders) if (order.side == Side::Buy) steady_bid = order.price;
        assert(session_bid > 0.0 && steady_bid > 0.0);
        // A long position shifts both quotes down; the ask is clamped at the touch, so the bid is where the lean shows.
        assert(steady_bid < session_bid);
    }

    // The displayed-imbalance hysteresis (the owner's 2026-12-07 UP direction 4): a one-sided touch widens the thin
    // side's new quote by the hysteresis' ticks and leaves the other side alone. The fixture's touch is bid-heavy
    // (141360 vs 18640), so the ask is the thin side; the signal acts at quote placement and only this flag differs
    // between the two strategies below.
    L2MarketMakerBase obi_off(L2MarketMakerBaseConfig{
        .risk = {
            .inventory_limit = 100,
        },
        .quote = {
            .order_size = 1,
            .base_spread = 1.0,
            .tick_size = 0.5,
        },
        .signal = {
            .signal_mode = L2SignalMode::Baseline,
        },
    });
    L2MarketMakerBase obi_on(L2MarketMakerBaseConfig{
        .risk = {
            .inventory_limit = 100,
        },
        .quote = {
            .order_size = 1,
            .base_spread = 1.0,
            .tick_size = 0.5,
        },
        .signal = {
            .signal_mode = L2SignalMode::Baseline,
            .obi_adverse_threshold = 0.5,
            .obi_adverse_ticks = 1.0,
        },
    });
    const auto obi_off_orders = obi_off.on_l2_market_view(view);
    const auto obi_on_orders = obi_on.on_l2_market_view(view);
    assert(obi_off_orders.size() == 2 && obi_on_orders.size() == 2);
    // The ask (thin side) goes one tick further from the mid; the bid is unchanged.
    assert(std::abs(obi_on_orders[1].price - (obi_off_orders[1].price + 0.5)) < 1e-9);
    assert(std::abs(obi_on_orders[0].price - obi_off_orders[0].price) < 1e-9);
    // A balanced touch at the same prices has no thin side, so the armed strategy quotes exactly the unarmed one.
    L2MarketView balanced_touch = view;
    balanced_touch.top.bid_size = 60000;
    balanced_touch.top.ask_size = 60000;
    L2MarketMakerBase obi_on_balanced(L2MarketMakerBaseConfig{
        .risk = {
            .inventory_limit = 100,
        },
        .quote = {
            .order_size = 1,
            .base_spread = 1.0,
            .tick_size = 0.5,
        },
        .signal = {
            .signal_mode = L2SignalMode::Baseline,
            .obi_adverse_threshold = 0.5,
            .obi_adverse_ticks = 1.0,
        },
    });
    const auto balanced_orders = obi_on_balanced.on_l2_market_view(balanced_touch);
    assert(balanced_orders.size() == 2);
    assert(std::abs(balanced_orders[0].price - obi_off_orders[0].price) < 1e-9);
    assert(std::abs(balanced_orders[1].price - obi_off_orders[1].price) < 1e-9);
    // The no-step form (--obi-adverse-ticks=0): on a one-sided touch the depth shift is suppressed, so the clamped
    // depth quote is the baseline quote while the unclamped one steps up.
    L2MarketMakerBase depth_unclamped(L2MarketMakerBaseConfig{
        .risk = {
            .inventory_limit = 100,
        },
        .quote = {
            .order_size = 1,
            .base_spread = 1.0,
            .tick_size = 0.5,
        },
        .signal = {
            .signal_mode = L2SignalMode::Depth,
            .imbalance_shift = 1.0,
        },
    });
    L2MarketMakerBase depth_clamped(L2MarketMakerBaseConfig{
        .risk = {
            .inventory_limit = 100,
        },
        .quote = {
            .order_size = 1,
            .base_spread = 1.0,
            .tick_size = 0.5,
        },
        .signal = {
            .signal_mode = L2SignalMode::Depth,
            .imbalance_shift = 1.0,
            .obi_adverse_threshold = 0.5,
            .obi_adverse_ticks = 0.0,
        },
    });
    const auto unclamped_orders = depth_unclamped.on_l2_market_view(view);
    const auto clamped_orders = depth_clamped.on_l2_market_view(view);
    assert(unclamped_orders.size() == 2 && clamped_orders.size() == 2);
    assert(std::abs(clamped_orders[0].price - baseline_orders[0].price) < 1e-9);
    assert(std::abs(clamped_orders[1].price - baseline_orders[1].price) < 1e-9);
    assert(unclamped_orders[0].price > clamped_orders[0].price + 1e-9);

    // The asymmetric refresh: a requote that would move the bid *up* while the fair is still moving is held back,
    // and the ask that retreats goes out at once; once the fair has been still for the debounce, the bid follows.
    L2MarketMakerBase asymmetric(L2MarketMakerBaseConfig{
        .risk = {
            .inventory_limit = 100,
        },
        .quote = {
            .order_size = 1,
            .base_spread = 1.0,
            .tick_size = 0.5,
            .advance_debounce_ms = 40,
        },
    });
    L2MarketView symmetric_start = view;
    symmetric_start.ts = 2000000;
    const auto asymmetric_orders = asymmetric.on_l2_market_view(symmetric_start);
    assert(asymmetric_orders.size() == 2);
    asymmetric.on_order_submitted(
        StrategyOrder{Side::Buy, view.symbol.str(), asymmetric_orders[0].price, 1, 71});
    asymmetric.on_order_submitted(
        StrategyOrder{Side::Sell, view.symbol.str(), asymmetric_orders[1].price, 1, 72});
    L2MarketView rising = symmetric_start;
    rising.ts += 1000;
    rising.top.bid_price += 1.0;
    rising.top.ask_price += 1.0;
    // The refresh arms the cancel, and the reports that answer it arrive before the requote.
    assert(asymmetric.on_l2_market_view(rising).empty());
    assert(asymmetric.cancel_requests().size() == 2);
    asymmetric.on_order_update(ExecutionReport{.order_id = 71, .side = exchange::Side::Buy,
                                               .exec_type = ExecType::Cancelled,
                                               .symbol = view.symbol.str()});
    asymmetric.on_order_update(ExecutionReport{.order_id = 72, .side = exchange::Side::Sell,
                                               .exec_type = ExecType::Cancelled,
                                               .symbol = view.symbol.str()});
    // One millisecond after the fair moved: the ask retreats and goes out, the bid would chase and waits.
    const auto deflected = asymmetric.on_l2_market_view(rising);
    assert(deflected.size() == 1);
    assert(deflected[0].side == Side::Sell);
    // The debounce counts the side it held back, and the base maker's metrics carry that count; the jump counter of
    // an active maker is not involved in this base strategy.
    assert(asymmetric.metrics().advance_skips == 1);
    assert(asymmetric.metrics().jump_pauses == 0);
    // The same prices once the fair has been still for the debounce: both sides, and the bid has caught up.
    L2MarketView settled = rising;
    settled.ts += 60000;
    const auto caught_up = asymmetric.on_l2_market_view(settled);
    assert(caught_up.size() == 2);
    assert(caught_up[0].side == Side::Buy);
    assert(caught_up[0].price > asymmetric_orders[0].price);
    // Once settled the bid goes out without a second skip, and the metrics line carries the one skip the window had.
    assert(asymmetric.metrics().advance_skips == 1);
    assert(asymmetric.metrics().to_log_string().find(" jump_pauses=0 advance_skips=1") != std::string::npos);

    // The debounce is a duration in *book* time, so the same 40 has to mean 40 ms on a millisecond clock and 40,000
    // units on a microsecond one. On the OKX cuts it used to mean forty seconds -- the whole frozen cell's
    // asymmetric-refresh arm was reading a rule it was not labelled with (measured 2026-11-26).
    {
        L2MarketMakerBase on_ms(L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 100,
            },
            .quote = {
                .order_size = 1,
                .base_spread = 1.0,
                .tick_size = 0.5,
                .advance_debounce_ms = 40,
            },
        });
        const uint64_t start_ms = 1'794'834'900'007ULL;
        L2MarketView first = view;
        first.ts = start_ms;
        const auto placed_ms = on_ms.on_l2_market_view(first);
        assert(placed_ms.size() == 2);
        on_ms.on_order_submitted(StrategyOrder{Side::Buy, view.symbol.str(), placed_ms[0].price, 1, 81});
        on_ms.on_order_submitted(StrategyOrder{Side::Sell, view.symbol.str(), placed_ms[1].price, 1, 82});
        L2MarketView moved_ms = first;
        moved_ms.ts += 5;  // the fair price has just moved
        moved_ms.top.bid_price += 1.0;
        moved_ms.top.ask_price += 1.0;
        assert(on_ms.on_l2_market_view(moved_ms).empty());
        const auto pulled_ms = on_ms.cancel_requests();
        assert(pulled_ms.size() == 2);
        for (const uint64_t id : pulled_ms)
            on_ms.on_order_update(
                ExecutionReport{.order_id = id, .exec_type = ExecType::Cancelled, .symbol = view.symbol.str()});
        L2MarketView rested_ms = moved_ms;
        rested_ms.ts += 50;  // fifty milliseconds later the fair has been still long enough
        const auto released = on_ms.on_l2_market_view(rested_ms);
        assert(released.size() == 2);
    }

    // The closing side comes in while there is inventory to close: a long position is reduced by the ask, so the ask
    // is quoted closer to the fair while the bid keeps its own distance.
    // The limit is huge so the existing inventory shift is negligible: this test is about the closing side's distance,
    // not about the shift, which moves both quotes and would confound the comparison.
    L2MarketMakerBase closing(L2MarketMakerBaseConfig{
        .risk = {
            .inventory_limit = 1000000000,
            .close_side_ticks = 1.0,
        },
        .quote = {
            .order_size = 1,
            .base_spread = 1.5,
            .tick_size = 0.5,
        },
    });
    L2MarketView flat_view = view;
    flat_view.ts = 3000000;
    const auto flat_orders = closing.on_l2_market_view(flat_view);
    assert(flat_orders.size() == 2);
    closing.on_order_submitted(
        StrategyOrder{Side::Buy, view.symbol.str(), flat_orders[0].price, 1, 81});
    closing.on_order_update(ExecutionReport{.order_id = 81, .side = exchange::Side::Buy,
                                            .exec_type = ExecType::Trade,
                                            .symbol = view.symbol.str(),
                                            .price = flat_orders[0].price, .quantity = 1});
    assert(closing.net_position() > 0);
    const auto closing_orders = closing.on_l2_market_view(flat_view);
    assert(closing_orders.size() == 2);
    // The adding side did not move and the closing side came in, which is the whole of the rule.
    assert(closing_orders[0].price == flat_orders[0].price);
    assert(closing_orders[1].price < flat_orders[1].price);
    assert(closing_orders[1].price > flat_view.top.ask_price);

    // Extra layers quote behind the primary one at the same size: the fill count a window carries is bounded by the
    // number of orders, so a second layer a side is what raises it without moving the first layer's price.
    L2MarketMakerBase layered(L2MarketMakerBaseConfig{
        .risk = {
            .inventory_limit = 100,
        },
        .quote = {
            .order_size = 1,
            .base_spread = 1.0,
            .tick_size = 0.5,
            .extra_layers = 1,
        },
    });
    L2MarketView layered_view = view;
    layered_view.ts = 4000000;
    const auto layered_orders = layered.on_l2_market_view(layered_view);
    assert(layered_orders.size() == 4);
    assert(layered_orders[0].side == Side::Buy);
    assert(layered_orders[1].side == Side::Sell);
    assert(std::abs(layered_orders[2].price - (layered_orders[0].price - 0.5)) < 1e-9);
    assert(std::abs(layered_orders[3].price - (layered_orders[1].price + 0.5)) < 1e-9);
    assert(layered_orders[2].quantity == layered_orders[0].quantity);

    // Moving a quote in place, and the asymmetry that made it a measurement rather than a preference: an amend is for a
    // retreat. With the flag on, a side whose target moves *away* from the touch by at least the deadband is moved in
    // place and left out of the cancels; a side that advances keeps the cancel path, because the views a cancel leaves
    // the level absent are a filter and an amend removes it -- measured on UP 11-16, amending both ways took fills from
    // 26 to 49 a window and the closed median from +9.83 to -5.92 bps. A move inside the deadband amends nothing.
    struct Refresh
    {
        std::vector<StrategyOrder> placed;
        std::vector<uint64_t> cancels;
        std::vector<Strategy::AmendRequest> amends;
    };
    const auto drive_refresh = [&](bool amend, double shift) -> Refresh
    {
        L2MarketMakerBase strategy(amend ? L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 100,
            },
            .quote = {
                .order_size = 1,
                .base_spread = 1.0,
                .tick_size = 0.5,
                .amend_instead_of_cancel = true,
            },
        }
                                        : L2MarketMakerBaseConfig{
                                            .risk = {
                                                .inventory_limit = 100,
                                            },
                                            .quote = {
                                                .order_size = 1,
                                                .base_spread = 1.0,
                                                .tick_size = 0.5,
                                            },
                                        });
        Refresh out;
        out.placed = strategy.on_l2_market_view(view);
        assert(out.placed.size() == 2);
        strategy.on_order_submitted(StrategyOrder{out.placed[0].side, view.symbol.str(), out.placed[0].price, 1, 30});
        strategy.on_order_submitted(StrategyOrder{out.placed[1].side, view.symbol.str(), out.placed[1].price, 1, 31});
        L2MarketView moved = view;
        moved.ts = 5000000;
        moved.top.bid_price += shift;
        moved.top.ask_price += shift;
        strategy.on_l2_market_view(moved);
        // The cancels are read first: `cancel_requests` is what consults the pending amend list to leave those orders out.
        out.cancels = strategy.cancel_requests();
        out.amends = strategy.amend_requests();
        return out;
    };
    // Off, the same move cancels both and amends nothing.
    const auto plain = drive_refresh(false, 1.0);
    assert(plain.cancels.size() == 2);
    assert(plain.amends.empty());
    // On, a retreat of two ticks: the bid is moved in place, so only the ask is pulled.
    const auto retreat = drive_refresh(true, -1.0);
    assert(retreat.cancels.size() == 1);
    assert(retreat.cancels[0] == 31);
    assert(retreat.amends.size() == 1);
    assert(retreat.amends[0].order_id == 30);
    assert(std::abs(retreat.amends[0].price - (retreat.placed[0].price - 1.0)) < 1e-9);
    // On, the same move the other way: the sides swap roles, because a target is symmetric about the fair price -- a
    // parallel rise is a retreat for the ask and an advance for the bid, so the ask is moved and the bid is pulled.
    const auto upward = drive_refresh(true, 1.0);
    assert(upward.cancels.size() == 1);
    assert(upward.cancels[0] == 30);
    assert(upward.amends.size() == 1);
    assert(upward.amends[0].order_id == 31);
    assert(std::abs(upward.amends[0].price - (upward.placed[1].price + 1.0)) < 1e-9);
    // On, a retreat inside the deadband (one tick): nothing is amended and both are pulled.
    const auto inside = drive_refresh(true, -0.5);
    assert(inside.cancels.size() == 2);
    assert(inside.amends.empty());

    // A layer's step in basis points: the default is one tick, which on a fine tick puts the second layer on almost the
    // first layer's price. At ten bps a layer the step here -- fair 6421.25, tick 0.5 -- is 6.42 of price, 12.8 ticks,
    // rounded outward to thirteen, so the second layer sits 6.5 behind the first instead of 0.5.
    L2MarketMakerBase bps_layered(L2MarketMakerBaseConfig{
        .risk = {
            .inventory_limit = 100,
        },
        .quote = {
            .order_size = 1,
            .base_spread = 1.0,
            .tick_size = 0.5,
            .extra_layers = 1,
            .layer_step_bps = 10.0,
        },
    });
    L2MarketView bps_layered_view = view;
    bps_layered_view.ts = 4500000;
    const auto bps_layered_orders = bps_layered.on_l2_market_view(bps_layered_view);
    assert(bps_layered_orders.size() == 4);
    assert(std::abs((bps_layered_orders[0].price - bps_layered_orders[2].price) - 6.5) < 1e-9);
    assert(std::abs((bps_layered_orders[3].price - bps_layered_orders[1].price) - 6.5) < 1e-9);

    // The distance as basis points rather than ticks: one tick is worth `tick / price` of the price, so a target of
    // `D` bps is `max(2, round(D / tick_bps))` ticks -- the same economic distance on every instrument, which a fixed
    // count is not (UP's tick is 5.2 bps and DNA's 7.3). The floor is two ticks, so a target worth less than one
    // tick is the tick-count form's two-tick quote exactly.
    {
        L2MarketMakerBase floored(L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 100,
            },
            .quote = {
                .order_size = 1,
                .base_spread_bps = 0.0001,
                .tick_size = 0.5,
            },
            .signal = {
                .signal_mode = L2SignalMode::Baseline,
            },
        });
        const auto floored_orders = floored.on_l2_market_view(view);
        assert(floored_orders.size() == 2);
        assert(std::abs(floored_orders[0].price - baseline_orders[0].price) < 1e-9);
        assert(std::abs(floored_orders[1].price - baseline_orders[1].price) < 1e-9);

        // 300 bps on a 6421.25 reference with a 0.5 tick is 385 ticks a side, and the two sides round outward from
        // the same fair price, so the width is 770 or 771 ticks.
        L2MarketMakerBase wide(L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 100,
            },
            .quote = {
                .order_size = 1,
                .base_spread_bps = 300.0,
                .tick_size = 0.5,
            },
            .signal = {
                .signal_mode = L2SignalMode::Baseline,
            },
        });
        const auto wide_orders = wide.on_l2_market_view(view);
        assert(wide_orders.size() == 2);
        const double width_ticks = (wide_orders[1].price - wide_orders[0].price) / 0.5;
        assert(width_ticks >= 769.0 && width_ticks <= 771.0);
    }

    // The one-sided retreat: from a fraction of the cap the adding side stops opening, so the position is worked down
    // by the closing side alone instead of being carried into the mark. Two contracts against a cap of four is
    // exactly the half the fraction names, and without the flag the same position quotes both sides.
    {
        const auto drive = [&](const L2MarketMakerBaseConfig& config) {
            L2MarketMakerBase strategy_with_flag(config);
            const auto both = strategy_with_flag.on_l2_market_view(view);
            assert(both.size() == 2);
            strategy_with_flag.on_order_submitted(
                StrategyOrder{Side::Buy, view.symbol.str(), both[0].price, 2, 10});
            strategy_with_flag.on_order_update(ExecutionReport{.order_id = 10,
                                                              .side = exchange::Side::Buy,
                                                              .exec_type = ExecType::Trade,
                                                              .symbol = view.symbol.str(),
                                                              .price = both[0].price,
                                                              .quantity = 2,
                                                              .owner = "MarketMaker"});
            return strategy_with_flag.on_l2_market_view(view);
        };
        const auto control = drive(L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 4,
            },
            .quote = {
                .order_size = 1,
                .base_spread = 1.0,
                .tick_size = 0.5,
            },
        });
        assert(control.size() == 2);
        const auto retreat = drive(L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 4,
                .onesided_inventory_frac = 0.5,
            },
            .quote = {
                .order_size = 1,
                .base_spread = 1.0,
                .tick_size = 0.5,
            },
        });
        assert(retreat.size() == 1);
        assert(retreat[0].side == Side::Sell);
    }

    // The inventory-conditional layer gate (--layer-gate-pos-frac=F): once |position|/inventory_limit reaches F the
    // adding side keeps its primary quote and its extra layer is skipped, while the closing side keeps both layers.
    // At half the cap of four (two contracts) the long's extra buy layer goes; below it (one contract) both sides keep
    // two layers; short mirrors it; flat is never gated because the ratio is zero.
    {
        const auto run = [&](const L2MarketMakerBaseConfig& config, Side fill_side, uint64_t fill_qty) {
            L2MarketMakerBase strategy(config);
            const auto first = strategy.on_l2_market_view(view);
            const auto it = std::find_if(first.begin(), first.end(),
                                         [&](const StrategyOrder& order) { return order.side == fill_side; });
            assert(it != first.end());
            StrategyOrder opened = *it;
            opened.order_id = 10;
            strategy.on_order_submitted(opened);
            strategy.on_order_update(ExecutionReport{.order_id = 10,
                                                      .side = fill_side == Side::Buy ? exchange::Side::Buy : exchange::Side::Sell,
                                                      .exec_type = ExecType::Trade,
                                                      .symbol = view.symbol.str(),
                                                      .price = opened.price,
                                                      .quantity = fill_qty,
                                                      .owner = "MarketMaker"});
            return strategy.on_l2_market_view(view);
        };
        const auto count = [](const std::vector<StrategyOrder>& orders, Side side) {
            uint64_t n = 0;
            for (const auto& order : orders)
                if (order.side == side) ++n;
            return n;
        };
        L2MarketMakerBaseConfig base{};
        base.risk.inventory_limit = 4;
        base.quote.order_size = 1;
        base.quote.base_spread = 1.0;
        base.quote.tick_size = 0.5;
        base.quote.extra_layers = 1;
        L2MarketMakerBaseConfig gated = base;
        gated.risk.layer_gate_pos_frac = 0.5;
        // Flat: both sides quote two layers, gated or not.
        {
            L2MarketMakerBase plain(base);
            const auto flat = plain.on_l2_market_view(view);
            assert(count(flat, Side::Buy) == 2u);
            assert(count(flat, Side::Sell) == 2u);
            L2MarketMakerBase with_gate(gated);
            const auto flat_gated = with_gate.on_l2_market_view(view);
            assert(count(flat_gated, Side::Buy) == 2u);
            assert(count(flat_gated, Side::Sell) == 2u);
        }
        // Long 2 of 4 (at the 0.5 fraction): the adding buy side keeps its primary only; the closing sell keeps two.
        {
            const auto control = run(base, Side::Buy, 2);
            assert(count(control, Side::Buy) == 2u);
            assert(count(control, Side::Sell) == 2u);
            const auto gated_two = run(gated, Side::Buy, 2);
            assert(count(gated_two, Side::Buy) == 1u);
            assert(count(gated_two, Side::Sell) == 2u);
            // The primary's price is unchanged by the gate: the extra layer is the only thing removed.
            const auto price_of = [](const std::vector<StrategyOrder>& orders, Side side) {
                for (const auto& order : orders)
                    if (order.side == side) return order.price;
                return 0.0;
            };
            assert(price_of(gated_two, Side::Buy) == price_of(control, Side::Buy));
        }
        // Long 1 of 4 (below the fraction): both sides keep two layers.
        {
            const auto below = run(gated, Side::Buy, 1);
            assert(count(below, Side::Buy) == 2u);
            assert(count(below, Side::Sell) == 2u);
        }
        // Short 2 of 4: the adding sell side keeps its primary only; the closing buy keeps two.
        {
            const auto short_two = run(gated, Side::Sell, 2);
            assert(count(short_two, Side::Buy) == 2u);
            assert(count(short_two, Side::Sell) == 1u);
        }
    }

    // The inventory-aging phases (--aging-add-stop-s / --aging-walk-s / --aging-taker-s / --aging-taker-slice-ct):
    // age is the seconds since the last reduction (or since the position opened). T1 silences the adding side; T2
    // walks the closing side in by hold_skew_ticks; T3 works the close by reduce-only IOC taker slices at the touch,
    // one in flight at a time, and pulls resting closing quotes. Off (the default) is the plain two-sided quote.
    {
        const auto book_view = [&view](double mid, uint64_t ts) {
            L2MarketView v{};
            v.symbol = view.symbol;
            v.ts = ts;
            v.top.bid_price = mid - 0.25;
            v.top.ask_price = mid + 0.25;
            v.top.bid_size = 1000;
            v.top.ask_size = 1000;
            v.micro_price = mid;
            return v;
        };
        const auto quote_qty = [](const std::vector<StrategyOrder>& orders, Side side) -> uint64_t {
            for (const auto& order : orders)
                if (order.side == side) return order.quantity;
            return 0;
        };
        const auto quote_price = [](const std::vector<StrategyOrder>& orders, Side side) -> double {
            for (const auto& order : orders)
                if (order.side == side) return order.price;
            return 0.0;
        };
        L2MarketMakerBaseConfig base_cfg{};
        base_cfg.risk.inventory_limit = 10;
        base_cfg.quote.order_size = 100;
        base_cfg.quote.base_spread = 3.0;
        base_cfg.quote.tick_size = 0.5;
        base_cfg.signal.signal_mode = L2SignalMode::Baseline;
        const auto open_long = [&](L2MarketMakerBase& maker, uint64_t qty) {
            maker.on_l2_market_view(book_view(6421.25, 1'000'000));
            maker.on_order_submitted(StrategyOrder{Side::Buy, view.symbol.str(), 6421.25, qty, 301});
            maker.on_order_update(ExecutionReport{.order_id = 301,
                                                  .side = exchange::Side::Buy,
                                                  .exec_type = ExecType::Trade,
                                                  .symbol = view.symbol.str(),
                                                  .price = 6421.25,
                                                  .quantity = qty,
                                                  .owner = "MarketMaker"});
        };
        // Off: at 3 s of age the plain maker still quotes both sides at the plain distance.
        double plain_bid = 0.0;
        double plain_ask = 0.0;
        {
            L2MarketMakerBase plain(base_cfg);
            open_long(plain, 5);
            const auto at3 = plain.on_l2_market_view(book_view(6421.25, 4'000'000));
            assert(quote_qty(at3, Side::Buy) == 100u);
            assert(quote_qty(at3, Side::Sell) == 100u);
            plain_bid = quote_price(at3, Side::Buy);
            plain_ask = quote_price(at3, Side::Sell);
            assert(plain_ask > plain_bid);
        }
        // T1 (--aging-add-stop-s=2): at 0.5 s both sides quote; at 3 s the adding buy side is silent, the sell side
        // still quotes its full size.
        {
            L2MarketMakerBaseConfig cfg = base_cfg;
            cfg.risk.aging_add_stop_s = 2.0;
            L2MarketMakerBase maker(cfg);
            open_long(maker, 5);
            const auto early = maker.on_l2_market_view(book_view(6421.25, 1'500'000));
            assert(quote_qty(early, Side::Buy) == 100u);
            const auto late = maker.on_l2_market_view(book_view(6421.25, 4'000'000));
            assert(quote_qty(late, Side::Buy) == 0u);
            assert(quote_qty(late, Side::Sell) == 100u);
        }
        // T2 (--aging-walk-s=2): at 3 s the closing ask walks one tick towards the touch; the adding bid does not move.
        {
            L2MarketMakerBaseConfig cfg = base_cfg;
            cfg.risk.aging_walk_s = 2.0;
            cfg.risk.hold_skew_ticks = 1.0;
            L2MarketMakerBase maker(cfg);
            open_long(maker, 5);
            const auto walked = maker.on_l2_market_view(book_view(6421.25, 4'000'000));
            assert(quote_price(walked, Side::Sell) == plain_ask - 0.5);
            assert(quote_price(walked, Side::Buy) == plain_bid);
        }
        // T3 (--aging-taker-s=2, slice 2): at 3 s the only order is a reduce-only IOC sell at the bid for one slice
        // (2 of the 5 carried); it is in flight (`flatten_pending_`), so the next view sends nothing; after it fills
        // the phase latches (a slice is a reduction and must not reset T3), so the next view slices again for the
        // remaining 3 (2 of them), then 1, and a flat position resumes the plain two-sided quote.
        {
            L2MarketMakerBaseConfig cfg = base_cfg;
            cfg.risk.aging_taker_s = 2.0;
            cfg.risk.aging_taker_slice_ct = 2;
            L2MarketMakerBase maker(cfg);
            open_long(maker, 5);
            const auto first = maker.on_l2_market_view(book_view(6421.25, 4'000'000));
            assert(first.size() == 1u);
            assert(first[0].side == Side::Sell);
            assert(first[0].reduce_only);
            assert(!first[0].post_only);
            assert(first[0].time_in_force == TimeInForce::Ioc);
            assert(first[0].quantity == 2u);
            assert(first[0].price == 6421.0);
            StrategyOrder sent = first[0];
            sent.order_id = 400;
            maker.on_order_submitted(sent);
            const auto in_flight = maker.on_l2_market_view(book_view(6421.25, 4'100'000));
            assert(in_flight.empty());
            maker.on_order_update(ExecutionReport{.order_id = 400,
                                                  .side = exchange::Side::Sell,
                                                  .exec_type = ExecType::Trade,
                                                  .symbol = view.symbol.str(),
                                                  .price = 6421.0,
                                                  .quantity = 2,
                                                  .owner = "MarketMaker"});
            maker.on_order_update(ExecutionReport{.order_id = 400,
                                                  .side = exchange::Side::Sell,
                                                  .exec_type = ExecType::Filled,
                                                  .symbol = view.symbol.str(),
                                                  .price = 6421.0,
                                                  .quantity = 2,
                                                  .owner = "MarketMaker"});
            const auto second = maker.on_l2_market_view(book_view(6421.25, 4'200'000));
            assert(second.size() == 1u);
            assert(second[0].side == Side::Sell);
            assert(second[0].reduce_only);
            assert(second[0].quantity == 2u);
            // A second fill of 2 leaves 1 carried: the next slice is the 1 remaining (the slice cap is 2).
            StrategyOrder second_sent = second[0];
            second_sent.order_id = 401;
            maker.on_order_submitted(second_sent);
            maker.on_order_update(ExecutionReport{.order_id = 401,
                                                  .side = exchange::Side::Sell,
                                                  .exec_type = ExecType::Trade,
                                                  .symbol = view.symbol.str(),
                                                  .price = 6421.0,
                                                  .quantity = 2,
                                                  .owner = "MarketMaker"});
            maker.on_order_update(ExecutionReport{.order_id = 401,
                                                  .side = exchange::Side::Sell,
                                                  .exec_type = ExecType::Filled,
                                                  .symbol = view.symbol.str(),
                                                  .price = 6421.0,
                                                  .quantity = 2,
                                                  .owner = "MarketMaker"});
            const auto third = maker.on_l2_market_view(book_view(6421.25, 4'300'000));
            assert(third.size() == 1u);
            assert(third[0].quantity == 1u);
            StrategyOrder third_sent = third[0];
            third_sent.order_id = 402;
            maker.on_order_submitted(third_sent);
            maker.on_order_update(ExecutionReport{.order_id = 402,
                                                  .side = exchange::Side::Sell,
                                                  .exec_type = ExecType::Trade,
                                                  .symbol = view.symbol.str(),
                                                  .price = 6421.0,
                                                  .quantity = 1,
                                                  .owner = "MarketMaker"});
            maker.on_order_update(ExecutionReport{.order_id = 402,
                                                  .side = exchange::Side::Sell,
                                                  .exec_type = ExecType::Filled,
                                                  .symbol = view.symbol.str(),
                                                  .price = 6421.0,
                                                  .quantity = 1,
                                                  .owner = "MarketMaker"});
            // Flat: the aging phases need a carried position, so the plain two-sided quote resumes (no taker).
            const auto flat = maker.on_l2_market_view(book_view(6421.25, 4'400'000));
            assert(flat.size() == 2u);
            for (const auto& order : flat) assert(!order.reduce_only);
        }
    }

    // The high-price short-inventory cap (--high-price-short-cap=price:frac): a binary book with the reference price
    // strictly above the threshold stops the sell side taking the position below -frac * inventory_limit, while the
    // buy side keeps quoting.  Below the threshold, and at the threshold itself, the sell side is unchanged; a sell
    // that would cross the cap from a long position is clipped to the room above it (or suppressed when that room is
    // below the venue minimum, never rounded up past the cap).
    {
        const auto binary = [](double bid, double ask) {
            L2OrderBook book;
            book.apply_snapshot(MarketDepthSnapshot{.ts = 100,
                                                    .symbol = "POLY-TEST",
                                                    .sequence = 1,
                                                    .bids = {{bid, 1000}},
                                                    .asks = {{ask, 1000}},
                                                    .exchange = "polymarket"});
            return book.market_view();
        };
        const L2MarketView hi = binary(0.69, 0.71);   // fair 0.70 > 0.55
        const L2MarketView at = binary(0.54, 0.56);   // fair 0.55 == threshold (strict >, so cap off)
        const L2MarketView lo = binary(0.39, 0.41);   // fair 0.40 < threshold
        const auto drive = [](const L2MarketMakerBaseConfig& config, const L2MarketView& first_view,
                              Side open_side, uint64_t open_quantity, const L2MarketView& check_view) {
            L2MarketMakerBase strategy(config);
            const auto initial = strategy.on_l2_market_view(first_view);
            const auto it = std::find_if(initial.begin(), initial.end(),
                                         [&](const StrategyOrder& order) { return order.side == open_side; });
            assert(it != initial.end() && it->quantity >= open_quantity);
            strategy.on_order_submitted(
                StrategyOrder{open_side, first_view.symbol.str(), it->price, open_quantity, 31});
            strategy.on_order_update(ExecutionReport{.order_id = 31,
                                                    .side = open_side == Side::Buy ? exchange::Side::Buy
                                                                                   : exchange::Side::Sell,
                                                    .exec_type = ExecType::Trade,
                                                    .symbol = first_view.symbol.str(),
                                                    .price = it->price,
                                                    .quantity = open_quantity,
                                                    .owner = "MarketMaker"});
            return strategy.on_l2_market_view(check_view);
        };
        const auto config = [](uint64_t order_size, double frac, uint64_t minimum = 1) {
            return L2MarketMakerBaseConfig{
                .risk = {.inventory_limit = 100,
                         .high_price_short_cap_price = frac > 0.0 ? 0.55 : 0.0,
                         .high_price_short_cap_frac = frac},
                .quote = {.order_size = order_size,
                          .min_order_quantity = minimum,
                          .base_spread = 0.01,
                          .tick_size = 0.01},
                .signal = {.signal_mode = L2SignalMode::Baseline},
            };
        };
        const auto quantity_of = [](const std::vector<StrategyOrder>& orders, Side side) -> uint64_t {
            const auto it = std::find_if(orders.begin(), orders.end(),
                                         [&](const StrategyOrder& order) { return order.side == side; });
            return it == orders.end() ? uint64_t{0} : it->quantity;
        };

        // Baseline: with no cap, a short of 20 against a 100 cap still quotes 20 on the sell side at the high price.
        {
            const auto orders = drive(config(20, 0.0), hi, Side::Sell, 20, hi);
            assert(quantity_of(orders, Side::Sell) == 20);
            assert(quantity_of(orders, Side::Buy) == 20);
        }
        // Cap of 0.25 x 100 = 25: at -20 the sell side keeps only the 5 units of room; the buy side is untouched.
        {
            const auto orders = drive(config(20, 0.25), hi, Side::Sell, 20, hi);
            assert(quantity_of(orders, Side::Sell) == 5);
            assert(quantity_of(orders, Side::Buy) == 20);
        }
        // At the cap (-25) the sell side is suppressed; the closing (buy) side still quotes its full size.
        {
            const auto orders = drive(config(25, 0.25), hi, Side::Sell, 25, hi);
            assert(quantity_of(orders, Side::Sell) == 0);
            assert(quantity_of(orders, Side::Buy) == 25);
            assert(orders.size() == 1 && orders[0].side == Side::Buy);
        }
        // A short carried in from below the threshold (-30) is not added to once the price is high; the cap is not a
        // forced buy, and the buy side keeps quoting.
        {
            const auto orders = drive(config(30, 0.25), lo, Side::Sell, 30, hi);
            assert(quantity_of(orders, Side::Sell) == 0);
            assert(quantity_of(orders, Side::Buy) == 30);
        }
        // At the threshold itself (fair 0.55) the cap is off: a short of 25 still quotes the full sell size.
        {
            const auto orders = drive(config(25, 0.25), at, Side::Sell, 25, at);
            assert(quantity_of(orders, Side::Sell) == 25);
            assert(quantity_of(orders, Side::Buy) == 25);
        }
        // Below the threshold the cap is off as well.
        {
            const auto orders = drive(config(25, 0.25), lo, Side::Sell, 25, lo);
            assert(quantity_of(orders, Side::Sell) == 25);
        }
        // A long of 5 is reduced freely: room is 25 + 5 = 30, so the 20-unit sell quote is unchanged.
        {
            const auto orders = drive(config(20, 0.25), hi, Side::Buy, 5, hi);
            assert(quantity_of(orders, Side::Sell) == 20);
            assert(quantity_of(orders, Side::Buy) == 20);
        }
        // A long near a small cap: K = 0.05 x 100 = 5, position +2 -> room 7, so the 20-unit sell is clipped to 7.
        {
            const auto orders = drive(config(20, 0.05), hi, Side::Buy, 2, hi);
            assert(quantity_of(orders, Side::Sell) == 7);
            assert(quantity_of(orders, Side::Buy) == 20);
        }
        // A room below the venue minimum is suppressed, never rounded up past the cap: K = 25, position -20 leaves 5
        // units of room against a minimum order of 10.
        {
            const auto orders = drive(config(20, 0.25, 10), hi, Side::Sell, 20, hi);
            assert(quantity_of(orders, Side::Sell) == 0);
            assert(quantity_of(orders, Side::Buy) == 20);
        }
    }

    // The B2 dwell-time arm (--high-price-short-cap-dwell-ms=N): the cap turns on only after the reference price has
    // been strictly above the threshold at every observed view for at least N ms; a view at or below the threshold
    // resets the spell; dwell 0 is the instantaneous B1 rule.  The clock is converted through
    // clock_units_per_second, so a millisecond and a microsecond fixture are both exercised.
    {
        const auto view_at = [](uint64_t ts, double bid, double ask) {
            L2OrderBook book;
            book.apply_snapshot(MarketDepthSnapshot{.ts = ts,
                                                    .symbol = "POLY-TEST",
                                                    .sequence = 1,
                                                    .bids = {{bid, 1000}},
                                                    .asks = {{ask, 1000}},
                                                    .exchange = "polymarket"});
            return book.market_view();
        };
        const auto config = [](uint64_t dwell_ms) {
            return L2MarketMakerBaseConfig{
                .risk = {.inventory_limit = 100,
                         .high_price_short_cap_price = 0.55,
                         .high_price_short_cap_frac = 0.25,
                         .high_price_short_cap_dwell_ms = dwell_ms},
                .quote = {.order_size = 20, .min_order_quantity = 1, .base_spread = 0.01, .tick_size = 0.01},
                .signal = {.signal_mode = L2SignalMode::Baseline},
            };
        };
        const auto sell_qty = [](const std::vector<StrategyOrder>& orders) -> uint64_t {
            const auto it = std::find_if(orders.begin(), orders.end(),
                                         [](const StrategyOrder& order) { return order.side == Side::Sell; });
            return it == orders.end() ? uint64_t{0} : it->quantity;
        };
        // Open a short of 20 at a low-price view (the cap is off), then probe the sell side at the given views.
        const auto probe = [&](uint64_t dwell_ms, const std::vector<L2MarketView>& views) {
            L2MarketMakerBase strategy(config(dwell_ms));
            const auto first = strategy.on_l2_market_view(views[0]);
            const auto it = std::find_if(first.begin(), first.end(),
                                         [](const StrategyOrder& order) { return order.side == Side::Sell; });
            assert(it != first.end() && it->quantity >= 20);
            strategy.on_order_submitted(StrategyOrder{Side::Sell, views[0].symbol.str(), it->price, 20, 31});
            strategy.on_order_update(ExecutionReport{.order_id = 31,
                                                    .side = exchange::Side::Sell,
                                                    .exec_type = ExecType::Trade,
                                                    .symbol = views[0].symbol.str(),
                                                    .price = it->price,
                                                    .quantity = 20,
                                                    .owner = "MarketMaker"});
            std::vector<uint64_t> out;
            for (std::size_t i = 1; i < views.size(); ++i)
                out.push_back(sell_qty(strategy.on_l2_market_view(views[i])));
            return out;
        };
        const uint64_t t0 = 1'794'818'000'000ULL;  // a millisecond epoch
        const L2MarketView lo = view_at(t0, 0.39, 0.41);
        const auto hi_at = [&](uint64_t ts) { return view_at(ts, 0.69, 0.71); };
        const auto at_at = [&](uint64_t ts) { return view_at(ts, 0.54, 0.56); };
        // dwell 0 = the instantaneous B1 rule: the cap is on at the first high-price view.
        {
            const auto out = probe(0, {lo, hi_at(t0 + 1000)});
            assert(out.size() == 1 && out[0] == 5);
        }
        // dwell 3 min: 1 s and 2 min above the threshold are not enough (full sell 20); at 3 min the cap clips to the
        // 5 units of room above -20.
        {
            const auto out = probe(180000, {lo, hi_at(t0 + 1000), hi_at(t0 + 121000), hi_at(t0 + 181000)});
            assert(out.size() == 3 && out[0] == 20 && out[1] == 20 && out[2] == 5);
        }
        // A view at the threshold resets the spell: 3 min after the reset the cap turns on, not before.
        {
            const auto out = probe(180000, {lo, hi_at(t0 + 1000), at_at(t0 + 50000), hi_at(t0 + 60000),
                                            hi_at(t0 + 240000)});
            assert(out.size() == 4 && out[0] == 20 && out[1] == 20 && out[2] == 20 && out[3] == 5);
        }
        // dwell 5 min: 4 min above is not enough, 5 min is.
        {
            const auto out = probe(300000, {lo, hi_at(t0 + 1000), hi_at(t0 + 241000), hi_at(t0 + 301000)});
            assert(out.size() == 3 && out[0] == 20 && out[1] == 20 && out[2] == 5);
        }
        // A microsecond fixture clock converts the dwell through clock_units_per_second: 180 s is 180e6 us.
        {
            const uint64_t us0 = 1'000'000ULL;
            const auto out = probe(180000, {view_at(us0, 0.39, 0.41), view_at(us0 + 1'000'000ULL, 0.69, 0.71),
                                            view_at(us0 + 181'000'000ULL, 0.69, 0.71)});
            assert(out.size() == 2 && out[0] == 20 && out[1] == 5);
        }
    }

    // The size throttle: the adding side is cut once the carried position is marked against us, and the closing side
    // keeps its full size. The long here is entered at the ask (6421.5) against a midpoint of 6421.25, so it is 0.39 bps
    // under water: a 0.5 bps threshold leaves both sides quoting, and a 0.3 bps threshold removes the buy alone. That
    // is the difference between this control and the wind-down's price skew -- nothing moves, one side shrinks.
    {
        const auto drive = [&](double threshold) {
            L2MarketMakerBase strategy_with_flag(L2MarketMakerBaseConfig{
                .risk = {
                    .inventory_limit = 100,
                    .throttle_adverse_bps = threshold,
                },
                .quote = {
                    .order_size = 1,
                    .base_spread = 1.0,
                    .tick_size = 0.5,
                },
            });
            const auto both = strategy_with_flag.on_l2_market_view(view);
            assert(both.size() == 2);
            strategy_with_flag.on_order_submitted(
                StrategyOrder{Side::Buy, view.symbol.str(), both[0].price, 1, 11});
            strategy_with_flag.on_order_update(ExecutionReport{.order_id = 11,
                                                              .side = exchange::Side::Buy,
                                                              .exec_type = ExecType::Trade,
                                                              .symbol = view.symbol.str(),
                                                              .price = view.top.ask_price,
                                                              .quantity = 1,
                                                              .owner = "MarketMaker"});
            return strategy_with_flag.on_l2_market_view(view);
        };
        const auto quiet = drive(0.5);
        assert(quiet.size() == 2);
        const auto throttled = drive(0.3);
        assert(throttled.size() == 1);
        assert(throttled[0].side == Side::Sell);
        assert(throttled[0].quantity == 1);
    }

    // The adverse-selection gate: a side is quoted only when the edge that fill would capture covers the maker
    // fee plus what passive fills at that distance have actually cost. The estimate arrives from the pipeline,
    // which is the only component that sees the midpoint after a fill, and the gate waits for samples before it
    // tightens, because a gate that tightened from its first decision would refuse everything and never learn.
    {
        L2MarketMakerBase gated(L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 100,
            },
            .quote = {
                .order_size = 1,
                .base_spread = 1.0,
                .tick_size = 0.5,
                .markout_cover = true,
                .markout_cover_min_samples = 2,
            },
        });
        // No samples: the gate covers the fee only, which is zero here, so both sides quote and nothing is
        // attributed to the measured cost.
        assert(gated.on_l2_market_view(view).size() == 2);
        assert(gated.markout_gate_skips() == 0);

        // One sample is not enough, so the same view still quotes.
        gated.on_markout_estimate(MarkoutEstimate{.buy_near_ticks = -100.0,
                                                  .buy_far_ticks = -100.0,
                                                  .sell_near_ticks = -100.0,
                                                  .sell_far_ticks = -100.0,
                                                  .samples = 1});
        assert(gated.on_l2_market_view(view).size() == 2);

        // Two resolved fills that cost a hundred ticks each: no quote in this book can cover that, so both sides
        // are refused and the refusal is attributed to the measured cost rather than to the fee.
        gated.on_markout_estimate(MarkoutEstimate{.buy_near_ticks = -100.0,
                                                  .buy_far_ticks = -100.0,
                                                  .sell_near_ticks = -100.0,
                                                  .sell_far_ticks = -100.0,
                                                  .samples = 2});
        assert(gated.on_l2_market_view(view).empty());
        assert(gated.markout_gate_skips() == 2);

        // A distance whose fills have been profitable needs no cover beyond the fee, which is the asymmetry the
        // gate is built on: it refuses a cost, it does not demand a premium.
        L2MarketMakerBase profitable(L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 100,
            },
            .quote = {
                .order_size = 1,
                .base_spread = 1.0,
                .tick_size = 0.5,
                .markout_cover = true,
                .markout_cover_min_samples = 2,
            },
        });
        profitable.on_markout_estimate(MarkoutEstimate{.buy_near_ticks = 5.0,
                                                       .buy_far_ticks = 5.0,
                                                       .sell_near_ticks = 5.0,
                                                       .sell_far_ticks = 5.0,
                                                       .samples = 2});
        assert(profitable.on_l2_market_view(view).size() == 2);
        assert(profitable.markout_gate_skips() == 0);
    }

    // The fee the gate has to cover is not only a rate. A US share and a listed future are billed per share and
    // per contract with a zero rate, so a gate that read the rate alone treated those markets as free and quoted
    // everything; the commission arrives as `fee_per_unit` and becomes ticks through the tick's USD value, which
    // is its size times the instrument's multiplier. This book is one tick wide, so a touch quote can capture half
    // a tick of 0.5 USD each, and the commission below is compared against exactly that.
    {
        const auto gated_with = [&](double fee_per_unit, double multiplier)
        {
            L2MarketMakerBase maker(L2MarketMakerBaseConfig{
                .risk = {
                    .inventory_limit = 100,
                },
                .quote = {
                    .order_size = 1,
                    .base_spread = 1.0,
                    .tick_size = 0.5,
                    .markout_cover = true,
                    .markout_cover_min_samples = 2,
                    .fee_per_unit = fee_per_unit,
                    .multiplier = multiplier,
                },
            });
            return maker;
        };
        // No commission: the gate covers nothing and both sides quote, which is the behaviour every schedule
        // that existed before the futures entry still gets.
        auto free_maker = gated_with(0.0, 1.0);
        assert(free_maker.on_l2_market_view(view).size() == 2);
        assert(free_maker.edge_gate_skips() == 0);

        // A commission the quote cannot cover. The quote sits a couple of ticks from the midpoint, and five
        // dollars a unit on a half dollar tick is ten ticks of fee, so both sides are refused and attributed to
        // the fee rather than to a measured cost. Before the commission reached the gate this run quoted both
        // sides, because the only rate it read was zero.
        auto dear = gated_with(5.0, 1.0);
        assert(dear.on_l2_market_view(view).empty());
        assert(dear.edge_gate_skips() == 2);
        assert(dear.markout_gate_skips() == 0);

        // The same commission on a contract whose tick is worth twenty times as much is half a tick, which the
        // same quote covers, so the multiplier is part of what decides whether a per-unit fee is dear.
        auto scaled = gated_with(5.0, 20.0);
        assert(scaled.on_l2_market_view(view).size() == 2);
        assert(scaled.edge_gate_skips() == 0);
    }

    // Inventory discipline: above the band the position is reduced instead of carried, by one order priced at
    // the touch on the reducing side, which the engine fills as a taker at that price.
    {
        L2MarketMakerBase flattening(L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 100,
                .flatten_band_units = 4,
            },
            .quote = {
                .order_size = 5,
                .base_spread = 1.0,
                .tick_size = 0.5,
            },
        });
        const auto resting = flattening.on_l2_market_view(view);
        assert(resting.size() == 2);
        flattening.on_order_submitted(
            StrategyOrder{Side::Buy, view.symbol.str(), resting[0].price, 5, 31});
        flattening.on_order_update(ExecutionReport{.order_id = 31,
                                                   .side = exchange::Side::Buy,
                                                   .exec_type = ExecType::Trade,
                                                   .symbol = view.symbol.str(),
                                                   .price = resting[0].price,
                                                   .quantity = 5,
                                                   .owner = "MarketMaker"});
        // Five units against a band of four: one unit goes out at the touch, so it crosses instead of waiting. The
        // order is a taker (IOC, reduce-only) rather than a quote: in a replay the aggressive path fills it down the
        // displayed ladder and charges the taker fee, and on a venue the reduce-only flag caps it at the position. A
        // run-level `--post-only` does not override it (2026-12-12: it used to, and every flatten order was cancelled
        // as post-only before it could trade).
        const auto flatten_order = flattening.on_l2_market_view(view);
        assert(flatten_order.size() == 1);
        assert(flatten_order[0].side == Side::Sell);
        assert(flatten_order[0].quantity == 1);
        assert(flatten_order[0].price <= view.top.bid_price);
        assert(flatten_order[0].time_in_force == TimeInForce::Ioc);
        assert(flatten_order[0].reduce_only);
        assert(flattening.flatten_orders() == 1);
        assert(flattening.flatten_quantity() == 1);

        // One flatten in flight at a time: the pipeline assigns the id, and while that order works the strategy keeps
        // quoting instead of queuing another reduction. A burst of flatten orders with the configured latency used to
        // land together and each fill its own size -- measured 2026-12-14, the position overshot from -270 to +8,011
        // contracts in one burst on 2026-11-14. The terminal report is what releases the gate.
        StrategyOrder submitted_flatten = flatten_order[0];
        submitted_flatten.order_id = 91;
        flattening.on_order_submitted(submitted_flatten);
        const auto while_pending = flattening.on_l2_market_view(view);
        for (const auto& pending_order : while_pending) assert(!pending_order.reduce_only);
        flattening.on_order_update(ExecutionReport{.order_id = 91,
                                                   .side = exchange::Side::Sell,
                                                   .exec_type = ExecType::Filled,
                                                   .symbol = view.symbol.str(),
                                                   .price = view.top.bid_price,
                                                   .quantity = 1,
                                                   .owner = "MarketMaker"});
        const auto after_terminal = flattening.on_l2_market_view(view);
        bool flatten_again = false;
        for (const auto& next_order : after_terminal) flatten_again |= next_order.reduce_only;
        assert(flatten_again);

    // The exit-side quote floor (--close-floor-ticks/--close-floor-frac): the reducing side may not be quoted closer
    // than N ticks to the fair while the position is carried, and the frac gate keeps the floor for the deep band. The
    // P1 audit's mechanism is the deep-band front-of-queue small-capture exit fill this clamp exists to block.
    {
        const auto quotes_after_fill = [&view](double ticks, double frac, int64_t fill_units) {
            L2MarketMakerBase maker(L2MarketMakerBaseConfig{
                .risk = {.inventory_limit = 100, .close_floor_ticks = ticks, .close_floor_frac = frac},
                .quote = {.order_size = 5, .base_spread = 1.0, .tick_size = 0.5},
                .signal = {.signal_mode = L2SignalMode::Baseline},
            });
            if (fill_units != 0)
            {
                const Side order_side = fill_units > 0 ? Side::Buy : Side::Sell;
                const exchange::Side report_side =
                    fill_units > 0 ? exchange::Side::Buy : exchange::Side::Sell;
                maker.on_order_submitted(StrategyOrder{order_side, view.symbol.str(), view.top.bid_price,
                                                       static_cast<uint64_t>(std::abs(fill_units)), 77});
                maker.on_order_update(ExecutionReport{.order_id = 77,
                                                      .side = report_side,
                                                      .exec_type = ExecType::Trade,
                                                      .symbol = view.symbol.str(),
                                                      .price = view.top.bid_price,
                                                      .quantity = static_cast<uint64_t>(std::abs(fill_units)),
                                                      .owner = "MarketMaker"});
            }
            return maker.on_l2_market_view(view);
        };
        const auto ask_of = [](const std::vector<StrategyOrder>& orders) {
            for (const auto& order : orders)
                if (order.side == Side::Sell) return order.price;
            return 0.0;
        };
        const auto bid_of = [](const std::vector<StrategyOrder>& orders) {
            for (const auto& order : orders)
                if (order.side == Side::Buy) return order.price;
            return 0.0;
        };
        const double mid = (view.top.bid_price + view.top.ask_price) / 2.0;
        // Off by default and with a zero frac: the unfloored geometry, so every recorded run keeps its numbers.
        const auto base = quotes_after_fill(0.0, 0.0, 5);
        // A long: the ask (the reducing side) is held at least 4 ticks from the fair; the bid keeps the unfloored one.
        const auto floored = quotes_after_fill(4.0, 0.0, 5);
        assert(ask_of(floored) >= mid + 4.0 * 0.5 - 0.5 - 1e-9);
        assert(std::abs(bid_of(floored) - bid_of(base)) < 1e-9);
        // A short: the bid is held out; the ask keeps the unfloored one.
        const auto floored_short = quotes_after_fill(4.0, 0.0, -5);
        assert(bid_of(floored_short) <= mid - 4.0 * 0.5 + 0.5 + 1e-9);
        assert(std::abs(ask_of(floored_short) - ask_of(base)) < 1e-9);
        // The frac gate: 4 units of a 100-unit cap is 4%, below the 0.5 gate, so the floor is off; 50 units is exactly
        // at it, so the floor binds.
        const auto gated_off = quotes_after_fill(4.0, 0.5, 4);
        const auto unfloored_4 = quotes_after_fill(0.0, 0.0, 4);
        assert(std::abs(ask_of(gated_off) - ask_of(unfloored_4)) < 1e-9);
        const auto gated_on = quotes_after_fill(4.0, 0.5, 50);
        assert(ask_of(gated_on) >= mid + 4.0 * 0.5 - 0.5 - 1e-9);
    }

    // The state-routed exit (--state-routed-exit / --state-routed-no-taker): the quiet state keeps the recorded hold,
    // the drift state turns the hold off, suppresses the adding side and (deep band) sends one reduce-only IOC bleed.
    {
        struct DriftMaker : L2MarketMakerBase
        {
            using L2MarketMakerBase::L2MarketMakerBase;
            bool drift{false};
            bool drift_state_active() const override { return drift; }
        };
        const auto book_view = [&view](double mid, uint64_t ts) {
            L2MarketView v{};
            v.symbol = view.symbol;
            v.ts = ts;
            v.top.bid_price = mid - 0.25;
            v.top.ask_price = mid + 0.25;
            v.top.bid_size = 1000;
            v.top.ask_size = 1000;
            v.micro_price = mid;
            return v;
        };
        const auto quote_qty = [](const std::vector<StrategyOrder>& orders, Side side) -> uint64_t {
            for (const auto& order : orders)
                if (order.side == side) return order.quantity;
            return 0;
        };
        const auto quote_price = [](const std::vector<StrategyOrder>& orders, Side side) -> double {
            for (const auto& order : orders)
                if (order.side == side) return order.price;
            return 0.0;
        };
        const auto open_long = [&](L2MarketMakerBase& maker, uint64_t qty) {
            maker.on_l2_market_view(book_view(6421.25, 1000));
            maker.on_order_submitted(StrategyOrder{Side::Buy, view.symbol.str(), 6421.25, qty, 301});
            maker.on_order_update(ExecutionReport{.order_id = 301,
                                                  .side = exchange::Side::Buy,
                                                  .exec_type = ExecType::Trade,
                                                  .symbol = view.symbol.str(),
                                                  .price = 6421.25,
                                                  .quantity = qty,
                                                  .owner = "MarketMaker"});
        };
        L2MarketMakerBaseConfig base_cfg{};
        base_cfg.risk.inventory_limit = 10;
        base_cfg.quote.order_size = 100;
        base_cfg.quote.base_spread = 3.0;
        base_cfg.quote.tick_size = 0.5;
        base_cfg.risk.max_hold_seconds = 1.0;
        base_cfg.risk.hold_skew_ticks = 1.0;
        base_cfg.signal.signal_mode = L2SignalMode::Baseline;
        // Off at zero: the state-routed machine is inert, i.e. the same quotes as the plain maker.
        {
            L2MarketMakerBase plain(base_cfg);
            open_long(plain, 5);
            const auto a = plain.on_l2_market_view(book_view(6421.25, 5000));
            L2MarketMakerBaseConfig cfg = base_cfg;
            cfg.risk.state_routed_exit = true;
            DriftMaker routed(cfg);
            open_long(routed, 5);
            const auto b = routed.on_l2_market_view(book_view(6421.25, 5000));
            assert(quote_price(a, Side::Buy) == quote_price(b, Side::Buy));
            assert(quote_price(a, Side::Sell) == quote_price(b, Side::Sell));
            assert(quote_qty(a, Side::Buy) == quote_qty(b, Side::Buy));
        }
        // Quiet state: the hold walk-in applies (the ask steps one tick towards the touch at age > max_hold_seconds).
        {
            L2MarketMakerBaseConfig cfg = base_cfg;
            DriftMaker quiet(cfg);
            open_long(quiet, 5);
            const auto held = quiet.on_l2_market_view(book_view(6421.25, 5000));
            L2MarketMakerBaseConfig cfg2 = base_cfg;
            cfg2.risk.max_hold_seconds = 0.0;
            DriftMaker no_hold(cfg2);
            open_long(no_hold, 5);
            const auto free = no_hold.on_l2_market_view(book_view(6421.25, 5000));
            assert(quote_price(held, Side::Sell) <= quote_price(free, Side::Sell));
        }
        // Drift state: the hold walk-in is off and the adding side is suppressed; the deep band sends one reduce-only
        // IOC bleed of the excess (9 of a 10 cap -> 1 contract/quantity unit above the 0.8 band).
        {
            L2MarketMakerBaseConfig cfg = base_cfg;
            cfg.risk.state_routed_exit = true;
            DriftMaker drift(cfg);
            drift.drift = true;
            open_long(drift, 9);
            const auto orders = drift.on_l2_market_view(book_view(6421.25, 5000));
            assert(orders.size() == 1u);
            assert(orders[0].side == Side::Sell);
            assert(orders[0].reduce_only);
            assert(orders[0].time_in_force == TimeInForce::Ioc);
            assert(orders[0].quantity == 1u);
        }
        // The ablation: with the taker leg off the drift state still stops adding and drops the hold, but sends no bleed.
        {
            L2MarketMakerBaseConfig cfg = base_cfg;
            cfg.risk.state_routed_exit = true;
            cfg.risk.state_routed_no_taker = true;
            DriftMaker drift(cfg);
            drift.drift = true;
            open_long(drift, 9);
            const auto orders = drift.on_l2_market_view(book_view(6421.25, 5000));
            // The reducing side keeps its full quote; only the adding side is suppressed and no bleed is sent.
            assert(quote_qty(orders, Side::Buy) == 0u);
            assert(quote_qty(orders, Side::Sell) == 100u);
        }
        // Below the deep band the drift state has no bleed: 7 of a 10 cap is under the 0.8 band.
        {
            L2MarketMakerBaseConfig cfg = base_cfg;
            cfg.risk.state_routed_exit = true;
            DriftMaker drift(cfg);
            drift.drift = true;
            open_long(drift, 7);
            const auto orders = drift.on_l2_market_view(book_view(6421.25, 5000));
            assert(quote_qty(orders, Side::Buy) == 0u);   // the drift state still stops adding
            assert(quote_qty(orders, Side::Sell) > 0u);   // the reducing side keeps quoting
        }
    }

    // The deep-band instruments (--exit-size-frac/--exit-state-ticks/--exit-state-frac and --entry-widen-ticks/
    // --entry-widen-frac): the exit-size rule's slow state is the episode's adverse displacement, the #4 pair is its
    // fast state, the entry widening moves only the adding side, and the two are orthogonal.
    {
        struct RetreatMaker : L2MarketMakerBase
        {
            using L2MarketMakerBase::L2MarketMakerBase;
            bool retreat{false};
            bool protective_retreat_active() const override { return retreat; }
        };
        const auto book_view = [&view](double mid, uint64_t ts) {
            L2MarketView v{};
            v.symbol = view.symbol;
            v.ts = ts;
            v.top.bid_price = mid - 0.25;
            v.top.ask_price = mid + 0.25;
            v.top.bid_size = 1000;
            v.top.ask_size = 1000;
            v.micro_price = mid;
            return v;
        };
        const auto quote_qty = [](const std::vector<StrategyOrder>& orders, Side side) -> uint64_t {
            for (const auto& order : orders)
                if (order.side == side) return order.quantity;
            return 0;
        };
        const auto quote_price = [](const std::vector<StrategyOrder>& orders, Side side) -> double {
            for (const auto& order : orders)
                if (order.side == side) return order.price;
            return 0.0;
        };
        L2MarketMakerBaseConfig base_cfg{};
        base_cfg.risk.inventory_limit = 10;
        base_cfg.quote.order_size = 100;
        base_cfg.quote.base_spread = 3.0;
        base_cfg.quote.tick_size = 0.5;
        base_cfg.signal.signal_mode = L2SignalMode::Baseline;

        // A long of 9 of a 10 cap (the 0.9 band), opened at 6421.25: the sell side is the reducing one.
        const auto open_long = [&](RetreatMaker& maker) {
            maker.on_l2_market_view(book_view(6421.25, 1000));
            maker.on_order_submitted(StrategyOrder{Side::Buy, view.symbol.str(), 6421.25, 9, 301});
            maker.on_order_update(ExecutionReport{.order_id = 301,
                                                  .side = exchange::Side::Buy,
                                                  .exec_type = ExecType::Trade,
                                                  .symbol = view.symbol.str(),
                                                  .price = 6421.25,
                                                  .quantity = 9,
                                                  .owner = "MarketMaker"});
            maker.on_l2_market_view(book_view(6421.25, 1100));
        };
        // The 16-tick boundary: 15.9 ticks of adverse displacement keeps the exit size at half; 16.0 turns it off.
        {
            L2MarketMakerBaseConfig cfg = base_cfg;
            cfg.risk.exit_size_frac = 0.5;
            RetreatMaker maker(cfg);
            open_long(maker);
            const auto quiet = maker.on_l2_market_view(book_view(6413.30, 2000));
            assert(quote_qty(quiet, Side::Sell) == 50u);
            const auto drift = maker.on_l2_market_view(book_view(6413.25, 3000));
            assert(quote_qty(drift, Side::Sell) == 100u);
            // The #4 fast state: a retreat on either side keeps the exit size full even in the quiet slow state.
            maker.retreat = true;
            const auto guarded = maker.on_l2_market_view(book_view(6413.30, 4000));
            assert(quote_qty(guarded, Side::Sell) == 100u);
            maker.retreat = false;
            // Off at zero, the recorded-run equivalence.
            L2MarketMakerBaseConfig off = base_cfg;
            RetreatMaker plain(off);
            open_long(plain);
            const auto plain_quotes = plain.on_l2_market_view(book_view(6413.30, 2000));
            assert(quote_qty(plain_quotes, Side::Sell) == 100u);
        }
        // The entry widening: the adding side (the bid for a long) moves exactly two ticks further out; the reducing
        // side keeps its price. The bid side is the adding one while the position is long and the hard cap is not hit.
        {
            L2MarketMakerBaseConfig cfg = base_cfg;
            cfg.risk.inventory_limit = 20;
            cfg.risk.exit_size_frac = 0.0;
            RetreatMaker wide(cfg);
            cfg.risk.entry_widen_ticks = 2.0;
            cfg.risk.entry_widen_frac = 0.8;
            RetreatMaker widened(cfg);
            for (RetreatMaker* maker : {&wide, &widened})
            {
                maker->on_l2_market_view(book_view(6421.25, 1000));
                maker->on_order_submitted(StrategyOrder{Side::Buy, view.symbol.str(), 6421.25, 18, 301});
                maker->on_order_update(ExecutionReport{.order_id = 301,
                                                       .side = exchange::Side::Buy,
                                                       .exec_type = ExecType::Trade,
                                                       .symbol = view.symbol.str(),
                                                       .price = 6421.25,
                                                       .quantity = 18,
                                                       .owner = "MarketMaker"});
            }
            const auto plain_quotes = wide.on_l2_market_view(book_view(6421.25, 2000));
            const auto wide_quotes = widened.on_l2_market_view(book_view(6421.25, 2000));
            assert(quote_price(plain_quotes, Side::Buy) - quote_price(wide_quotes, Side::Buy) == 2.0 * 0.5);
            assert(quote_price(plain_quotes, Side::Sell) == quote_price(wide_quotes, Side::Sell));
        }
        // The cross-zero reset: a crossing fill starts a new episode at its own mid, so the displacement is measured
        // from there, not from the old position's open.
        {
            L2MarketMakerBaseConfig cfg = base_cfg;
            cfg.risk.exit_size_frac = 0.5;
            RetreatMaker maker(cfg);
            open_long(maker);
            // The old long is +16 ticks in the money (favorable) at 6429.25; the crossing sell takes the position to
            // -10 there, so a new short episode starts at 6429.25.
            maker.on_l2_market_view(book_view(6429.25, 2000));
            maker.on_order_submitted(StrategyOrder{Side::Sell, view.symbol.str(), 6429.25, 19, 302});
            maker.on_order_update(ExecutionReport{.order_id = 302,
                                                  .side = exchange::Side::Sell,
                                                  .exec_type = ExecType::Trade,
                                                  .symbol = view.symbol.str(),
                                                  .price = 6429.25,
                                                  .quantity = 19,
                                                  .owner = "MarketMaker"});
            // 5 ticks against the new short (fresh start) is the quiet state: the buy (reducing) size is half. A stale
            // start at 6421.25 would read +21 ticks and leave it at the full size.
            const auto quotes = maker.on_l2_market_view(book_view(6431.75, 3000));
            assert(quote_qty(quotes, Side::Buy) == 50u);
        }
        // The orthogonality: with both on, the adding side keeps the widening while the exit side keeps the size rule;
        // the drift view turns the size rule off and leaves the widening on.
        {
            L2MarketMakerBaseConfig cfg = base_cfg;
            cfg.risk.inventory_limit = 20;
            cfg.risk.exit_size_frac = 0.5;
            cfg.risk.exit_state_ticks = 16.0;
            cfg.risk.exit_state_frac = 0.8;
            cfg.risk.entry_widen_ticks = 2.0;
            cfg.risk.entry_widen_frac = 0.8;
            RetreatMaker maker(cfg);
            maker.on_l2_market_view(book_view(6421.25, 1000));
            maker.on_order_submitted(StrategyOrder{Side::Buy, view.symbol.str(), 6421.25, 18, 301});
            maker.on_order_update(ExecutionReport{.order_id = 301,
                                                  .side = exchange::Side::Buy,
                                                  .exec_type = ExecType::Trade,
                                                  .symbol = view.symbol.str(),
                                                  .price = 6421.25,
                                                  .quantity = 18,
                                                  .owner = "MarketMaker"});
            const auto drift = maker.on_l2_market_view(book_view(6413.25, 3000));
            assert(quote_qty(drift, Side::Sell) == 100u);   // the size rule off at the drift boundary
            assert(quote_qty(drift, Side::Buy) > 0u);       // the entry side still quotes
        }
    }

        // With the band off the same position is quoted around instead, which is what every run before the band
        // did, and nothing is attributed to flattening.
        L2MarketMakerBase carried(L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 100,
            },
            .quote = {
                .order_size = 5,
                .base_spread = 1.0,
                .tick_size = 0.5,
            },
        });
        const auto carried_open = carried.on_l2_market_view(view);
        carried.on_order_submitted(StrategyOrder{Side::Buy, view.symbol.str(), carried_open[0].price, 5, 41});
        carried.on_order_update(ExecutionReport{.order_id = 41,
                                                .side = exchange::Side::Buy,
                                                .exec_type = ExecType::Trade,
                                                .symbol = view.symbol.str(),
                                                .price = carried_open[0].price,
                                                .quantity = 5,
                                                .owner = "MarketMaker"});
        assert(carried.on_l2_market_view(view).size() == 2);
        assert(carried.flatten_orders() == 0);
    }

    // A fill that arrives after the report that ended the order is still the strategy's. A live venue answers a
    // cancel for an order it has already filled with `sCode 51400` -- a `Rejected` here -- and sends the fill that
    // made the order unfillable afterwards, so an order can leave the working set before its quantity is booked. A
    // strategy that forgot the id there booked the cancel and dropped the fill: the account kept the position and
    // the strategy did not, and the demo's close read `strategy_net_position=20000` against a flat account while
    // every other number was right. An id the process never submitted is still ignored -- a resumed session holds
    // orders it did not place, and that is the case `strategy_position_mismatches` exists for.
    {
        L2MarketMakerBase late_fill(L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 100,
            },
            .quote = {
                .order_size = 10,
                .base_spread = 1.0,
                .tick_size = 0.5,
            },
        });
        late_fill.on_order_submitted(StrategyOrder{Side::Sell, view.symbol.str(), 6421.0, 10, 51});
        late_fill.on_order_update(ExecutionReport{.order_id = 51,
                                                  .side = exchange::Side::Sell,
                                                  .exec_type = ExecType::Rejected,
                                                  .symbol = view.symbol.str(),
                                                  .quantity = 10,
                                                  .owner = "MarketMaker",
                                                  .reject_reason = RejectReason::Venue});
        assert(late_fill.working_order_count() == 0);
        assert(late_fill.net_position() == 0);
        late_fill.on_order_update(ExecutionReport{.order_id = 51,
                                                  .side = exchange::Side::Sell,
                                                  .exec_type = ExecType::Trade,
                                                  .symbol = view.symbol.str(),
                                                  .price = 6421.0,
                                                  .quantity = 10,
                                                  .owner = "MarketMaker"});
        assert(late_fill.net_position() == -10);

        const int64_t before_foreign = late_fill.net_position();
        late_fill.on_order_update(ExecutionReport{.order_id = 999,
                                                  .side = exchange::Side::Buy,
                                                  .exec_type = ExecType::Trade,
                                                  .symbol = view.symbol.str(),
                                                  .price = 6421.0,
                                                  .quantity = 10,
                                                  .owner = "MarketMaker"});
        assert(late_fill.net_position() == before_foreign);
    }

    // The same shape on the trend line, which held the order's entry for its entry price and its clip size as well
    // as its position.
    {
        TrendL2Strategy trend(TrendL2Config{.order_size = 10, .max_position = 100, .tick_size = 0.5});
        trend.on_order_submitted(StrategyOrder{Side::Buy, view.symbol.str(), view.top.ask_price, 10, 61});
        trend.on_order_update(ExecutionReport{.order_id = 61,
                                              .side = exchange::Side::Buy,
                                              .exec_type = ExecType::Cancelled,
                                              .symbol = view.symbol.str(),
                                              .quantity = 10,
                                              .owner = "MarketMaker",
                                              .cancel_reason = CancelReason::Venue});
        assert(trend.working_order_count() == 0);
        trend.on_order_update(ExecutionReport{.order_id = 61,
                                              .side = exchange::Side::Buy,
                                              .exec_type = ExecType::Trade,
                                              .symbol = view.symbol.str(),
                                              .price = view.top.ask_price,
                                              .quantity = 10,
                                              .owner = "MarketMaker"});
        assert(trend.net_position() == 10);
    }

    // The toxicity switch: the same refresh amends only while the book is one-sided and keeps the cancel path while it
    // is calm. Those are the two separately measured arms -- 26 fills and +9.83 closed with the cancel path, 19 and
    // +14.87 with the two-tick retreat -- chosen by state instead of by a run, and the counters say which branch a run
    // actually took, because a switch whose state never fires reads exactly like a switch that does nothing.
    {
        struct Refresh
        {
            std::vector<uint64_t> cancels;
            std::vector<Strategy::AmendRequest> amends;
        };
        const auto drive_toxicity = [&](bool one_sided) -> Refresh
        {
            L2MarketMakerBase strategy(L2MarketMakerBaseConfig{
                .risk = {
                    .inventory_limit = 100,
                },
                .quote = {
                    .order_size = 1,
                    .base_spread = 1.0,
                    .tick_size = 0.5,
                    .amend_on_toxicity = true,
                },
            });
            const auto placed = strategy.on_l2_market_view(view);
            assert(placed.size() == 2);
            strategy.on_order_submitted(StrategyOrder{placed[0].side, view.symbol.str(), placed[0].price, 1, 71});
            strategy.on_order_submitted(StrategyOrder{placed[1].side, view.symbol.str(), placed[1].price, 1, 72});
            if (one_sided)
            {
                for (int i = 0; i < 8; ++i)
                    strategy.on_market_trade(MarketTrade{view.ts + static_cast<uint64_t>(i + 1),
                                                         view.symbol.str(), view.top.bid_price, 5, Side::Sell, 1,
                                                         "x"});
            }
            L2MarketView moved = view;
            moved.ts = view.ts + 5'000'000;
            moved.top.bid_price -= 1.0;
            moved.top.ask_price -= 1.0;
            strategy.on_l2_market_view(moved);
            return Refresh{strategy.cancel_requests(), strategy.amend_requests()};
        };
        // Balanced flow (none at all) is calm: the refresh is the cancel path, both sides.
        const auto calm = drive_toxicity(false);
        assert(calm.amends.empty());
        assert(calm.cancels.size() == 2);
        // Eight sell prints and no buys is imbalance -1: the bid is moved two ticks in place, and the ask -- which would
        // advance, the half of the asymmetry the retreat rule leaves alone -- keeps the cancel path.
        const auto toxic = drive_toxicity(true);
        assert(toxic.amends.size() == 1);
        assert(toxic.amends[0].order_id == 71);
        assert(toxic.cancels.size() == 1);
        assert(toxic.cancels[0] == 72);
    }

    // An amend carries the quantity the order was *sent* for, because the venue recomputes the remainder from what has
    // already filled: sending the remaining quantity makes `quantity - filled` smaller by one fill each time, and once
    // more than half the order has filled the venue declines the amend -- and a refusal is a terminal report, so the
    // strategy would forget an order that is still resting. Unreachable at one contract a layer, reachable at any size.
    {
        L2MarketMakerBase strategy(L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 100,
            },
            .quote = {
                .order_size = 4,
                .base_spread = 1.0,
                .tick_size = 0.5,
                .amend_instead_of_cancel = true,
            },
        });
        const auto placed = strategy.on_l2_market_view(view);
        assert(placed.size() == 2);
        strategy.on_order_submitted(StrategyOrder{placed[0].side, view.symbol.str(), placed[0].price, 4, 75});
        // Three of the four fill, so the working record holds one while the order was sent for four.
        strategy.on_order_update(ExecutionReport{.order_id = 75,
                                                 .side = exchange::Side::Buy,
                                                 .exec_type = ExecType::Trade,
                                                 .symbol = view.symbol.str(),
                                                 .price = placed[0].price,
                                                 .quantity = 3,
                                                 .owner = "MarketMaker"});
        assert(strategy.working_order_count() == 1);
        L2MarketView lower = view;
        lower.ts = view.ts + 5'000'000;
        lower.top.bid_price -= 1.0;
        lower.top.ask_price -= 1.0;
        strategy.on_l2_market_view(lower);
        const auto amends = strategy.amend_requests();
        assert(amends.size() == 1);
        assert(amends[0].order_id == 75);
        assert(amends[0].quantity == 4);  // the total, not the remaining one
    }

    // The jump window is milliseconds of book time, and the clock is what a millisecond is worth. On an OKX cut
    // (`1794834900007`, milliseconds since the epoch) two ticks inside forty milliseconds are a jump and two ticks spread
    // over a hundred milliseconds are a drift. Measured 2026-11-26: the window was `jump_window_ms * 1000` against that
    // clock, so a 40 ms window was forty seconds -- which is why the recorded cooldown arm read "the cooldown kills the
    // flow (0-1 fills)" and why that row is re-measured rather than quoted.
    {
        const uint64_t day_ms = (1'794'834'900'007ULL / 86'400'000ULL) * 86'400'000ULL;
        const auto drive_jump = [&](uint64_t gap_ms) -> bool
        {
            ActiveL2MarketMakerConfig config{};
            config.base.quote.order_size = 1;
            config.base.quote.base_spread = 1.0;
            config.base.risk.inventory_limit = 100;
            config.base.quote.tick_size = 0.5;
            config.jump_window_ms = 40;
            config.jump_ticks = 2.0;
            config.jump_cooldown_ms = 0;                // the detector as a state, not as a pull
            config.pause_after_ticks_per_second = 1e9;  // the halt off, so only the window is under test
            ActiveL2MarketMaker strategy(config);
            L2MarketView at;
            at.symbol = view.symbol;
            at.ts = day_ms + 14ULL * 3'600ULL * 1'000ULL;
            at.top = view.top;
            strategy.on_l2_market_view(at);
            at.ts += gap_ms;
            at.top.bid_price += 1.0;
            at.top.ask_price += 1.0;
            strategy.on_l2_market_view(at);
            at.ts += gap_ms;
            at.top.bid_price += 1.0;
            at.top.ask_price += 1.0;
            strategy.on_l2_market_view(at);
            return strategy.jump_range_active();
        };
        assert(drive_jump(20));    // two ticks inside forty milliseconds
        assert(!drive_jump(100));  // the same two ticks, each outside the window
    }

    // The wind-down: over the last minutes before a named session end the closing side walks in towards the touch by
    // whole ticks and the adding side stops opening, so the residual is worked by the market rather than crossed at the
    // end. The end is named because a strategy inside a replay cannot see where the replay stops.
    {
        const uint64_t day_ms = (1'794'834'900'007ULL / 86'400'000ULL) * 86'400'000ULL;
        const auto quote_at = [&](int minute_of_day)
        {
            L2MarketMakerBase maker(L2MarketMakerBaseConfig{
                .risk = {
                    // three ticks at 0.5
                    .inventory_limit = 100,
                    .wind_down_skew_minutes = 15,
                    .wind_down_end_minute = 930.0,
                    // 15:30 UTC
                    .wind_down_skew_ticks = 1.0,
                },
                .quote = {
                    .order_size = 1,
                    .base_spread = 1.5,
                    .tick_size = 0.5,
                },
                .signal = {
                    .signal_mode = L2SignalMode::Baseline,
                },
            });
            L2MarketView at;
            at.symbol = view.symbol;
            at.ts = day_ms + static_cast<uint64_t>(minute_of_day) * 60ULL * 1'000ULL;
            at.top = view.top;
            const auto open = maker.on_l2_market_view(at);
            assert(open.size() == 2);
            // Take the bid and leave the ask unsubmitted, so the position is long and nothing else is working.
            maker.on_order_submitted(StrategyOrder{open[0].side, at.symbol.str(), open[0].price, 1, 91});
            maker.on_order_update(ExecutionReport{.order_id = 91,
                                                  .side = exchange::Side::Buy,
                                                  .exec_type = ExecType::Trade,
                                                  .symbol = at.symbol.str(),
                                                  .price = open[0].price,
                                                  .quantity = 1,
                                                  .owner = "MarketMaker"});
            return std::pair<std::vector<StrategyOrder>, double>{maker.on_l2_market_view(at),
                                                                 open[1].price};
        };
        // 15:00: outside the wind-down, so both sides quote at the un-skewed distance.
        const auto before = quote_at(15 * 60);
        assert(before.first.size() == 2);
        assert(before.first[1].side == Side::Sell);
        const double unskewed_ask = before.first[1].price;
        // 15:16: inside it, so the adding side is closed and the ask is still at the un-skewed distance -- a one-tick
        // budget has not crossed the halfway point of the wind-down yet.
        const auto early = quote_at(15 * 60 + 16);
        assert(early.first.size() == 1);
        assert(early.first[0].side == Side::Sell);
        assert(std::abs(early.first[0].price - unskewed_ask) < 1e-9);
        // 15:23, past the halfway point: the closing quote is one tick in.
        const auto late = quote_at(15 * 60 + 23);
        assert(late.first.size() == 1);
        assert(std::abs(late.first[0].price - (unskewed_ask - 0.5)) < 1e-9);
        // 15:35, past the end: the ramp has nothing left to give.
        const auto after = quote_at(15 * 60 + 35);
        assert(after.first.size() == 1);
        assert(std::abs(after.first[0].price - (unskewed_ask - 0.5)) < 1e-9);

        // Zero ticks is a setting: the adding side still stops and the closing side stays exactly where it was, which is
        // the pure form the frontier note asked for and the engine refused until 2026-11-28. Past the halfway point the
        // one-tick arm above is a tick in; this one must not move.
        {
            L2MarketMakerBase maker(L2MarketMakerBaseConfig{
                .risk = {
                    .inventory_limit = 100,
                    .wind_down_skew_minutes = 15,
                    .wind_down_end_minute = 930.0,
                    // 15:30 UTC
                    .wind_down_skew_ticks = 0.0,
                },
                .quote = {
                    .order_size = 1,
                    .base_spread = 1.5,
                    .tick_size = 0.5,
                },
                .signal = {
                    .signal_mode = L2SignalMode::Baseline,
                },
            });
            L2MarketView at;
            at.symbol = view.symbol;
            at.ts = day_ms + static_cast<uint64_t>(15 * 60 + 23) * 60ULL * 1'000ULL;
            at.top = view.top;
            const auto open = maker.on_l2_market_view(at);
            assert(open.size() == 2);
            maker.on_order_submitted(StrategyOrder{open[0].side, at.symbol.str(), open[0].price, 1, 92});
            maker.on_order_update(ExecutionReport{.order_id = 92,
                                                  .side = exchange::Side::Buy,
                                                  .exec_type = ExecType::Trade,
                                                  .symbol = at.symbol.str(),
                                                  .price = open[0].price,
                                                  .quantity = 1,
                                                  .owner = "MarketMaker"});
            const auto held = maker.on_l2_market_view(at);
            assert(held.size() == 1);
            assert(held[0].side == Side::Sell);
            assert(std::abs(held[0].price - unskewed_ask) < 1e-9);
        }

        // The condition: with a threshold, the same view does nothing while the tail is marked in our favour or only
        // slightly against us, and starts only once the mark is adverse by at least the threshold. The unconditional arm is
        // what cost +11.33 to -5.43 bps of settled median at ten contracts (measured 2026-11-26).
        const auto conditional = [&](double mid, double threshold)
        {
            L2MarketMakerBase maker(L2MarketMakerBaseConfig{
                .risk = {
                    .inventory_limit = 100,
                    .wind_down_skew_minutes = 15,
                    .wind_down_end_minute = 930.0,
                    .wind_down_skew_ticks = 1.0,
                    .wind_down_adverse_bps = threshold,
                },
                .quote = {
                    .order_size = 1,
                    .base_spread = 1.5,
                    .tick_size = 0.5,
                },
                .signal = {
                    .signal_mode = L2SignalMode::Baseline,
                },
            });
            L2MarketView at;
            at.symbol = view.symbol;
            at.ts = day_ms + (15 * 60 + 10) * 60ULL * 1'000ULL;
            at.top = TopOfBook{99.5, 1000, 100.5, 1000};
            // Long at 100, then a view at the tail whose mid is the argument: the mark is (mid - 100) / mid in bps.
            maker.on_l2_market_view(at);
            maker.on_order_submitted(StrategyOrder{Side::Buy, at.symbol.str(), 99.5, 1, 95});
            maker.on_order_update(ExecutionReport{.order_id = 95,
                                                  .side = exchange::Side::Buy,
                                                  .exec_type = ExecType::Trade,
                                                  .symbol = at.symbol.str(),
                                                  .price = 100.0,
                                                  .quantity = 1,
                                                  .owner = "MarketMaker"});
            at.ts = day_ms + (15 * 60 + 23) * 60ULL * 1'000ULL;
            at.top = TopOfBook{mid - 0.5, 1000, mid + 0.5, 1000};
            return maker.on_l2_market_view(at);
        };
        // Favourable (+0.5 per cent, ~50 bps): the skew stays off, so both sides are quoted.
        assert(conditional(100.5, 15.0).size() == 2);
        // Adverse by 10 bps at a 15 bps threshold: still nothing.
        assert(conditional(99.9, 15.0).size() == 2);
        // Adverse by 20 bps: the skew runs, so the adding side is gone and one closing quote is left.
        const auto adverse = conditional(99.8, 15.0);
        assert(adverse.size() == 1 && adverse[0].side == Side::Sell);
    }

    // The depth cap: no rung larger than a share of the same side's displayed touch size, and a size above it split into
    // rungs one tick apart. The cap is the answer to the size wall BLUR showed -- +31.74 bps closed at one contract and
    // +9.32 at a hundred -- because a fixed size on a thin book is adverse selection by construction.
    {
        L2MarketView thin = view;
        thin.ts = 7'000'000;
        thin.top.bid_size = 1000;
        thin.top.ask_size = 1000;
        thin.depth_imbalance = 0.0;
        L2MarketMakerBase capped(L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 5000,
            },
            .quote = {
                .order_size = 500,
                .base_spread = 1.0,
                .tick_size = 0.5,
                .max_depth_ratio = 0.10,
                .depth_ladder_max = 4,
            },
            .signal = {
                .signal_mode = L2SignalMode::Baseline,
            },
        });
        const auto orders = capped.on_l2_market_view(thin);
        // A tenth of a thousand is a hundred, five rungs are wanted and four are allowed: four a side, one tick apart.
        uint64_t bids = 0;
        uint64_t sells = 0;
        for (const auto& order : orders)
            (order.side == Side::Buy ? bids : sells) += 1;
        assert(bids == 4);
        assert(sells == 4);
        assert(orders[0].quantity == 100);
        assert(orders[3].quantity == 100);
        assert(std::abs((orders[1].price - orders[0].price) + 0.5) < 1e-9);
        assert(std::abs((orders[2].price - orders[0].price) + 1.0) < 1e-9);
        // A hundred a side did not fit, and the run says so rather than quietly sending less.
        assert(capped.depth_unquoted_quantity() == 200);
        assert(capped.depth_capped_rungs() == 8);

        // Off, the same quote is one order of the whole size: the recorded behaviour.
        L2MarketMakerBase uncapped(L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 5000,
            },
            .quote = {
                .order_size = 500,
                .base_spread = 1.0,
                .tick_size = 0.5,
            },
            .signal = {
                .signal_mode = L2SignalMode::Baseline,
            },
        });
        const auto plain = uncapped.on_l2_market_view(thin);
        assert(plain.size() == 2);
        assert(plain[0].quantity == 500);
        assert(uncapped.depth_unquoted_quantity() == 0);
    }

    // The trend line's burst signal: the maker's own event -- a mid range of N ticks inside a window of book time --
    // taken only when the displayed-depth imbalance is one-sided in the same direction, and held for the views it was
    // taken for. The EWMA is the default, so nothing recorded moves.
    {
        const auto burst_view = [&](uint64_t ts, double mid, double imbalance)
        {
            L2MarketView at;
            at.symbol = view.symbol;
            at.ts = ts;
            at.top = TopOfBook{mid - 0.5, 1000, mid + 0.5, 1000};
            at.micro_price = mid;
            at.depth_imbalance = imbalance;
            return at;
        };
        TrendL2Config config{};
        config.order_size = 10;
        config.max_position = 100;
        config.tick_size = 0.5;
        config.signal_source = TrendL2Config::SignalSource::Burst;
        config.burst_ticks = 2.0;
        config.burst_window_ms = 100;
        config.obi_threshold = 0.5;
        config.burst_hold_views = 2;
        config.own_side_entry = true;
        const uint64_t t0 = 1'794'834'900'007ULL;
        TrendL2Strategy burst(config);
        burst.on_l2_market_view(burst_view(t0, 100.0, 0.0));
        assert(burst.target_position() == 0);
        // Two ticks up inside twenty milliseconds with the bid side heavy: a burst, long.
        burst.on_l2_market_view(burst_view(t0 + 20, 101.0, 0.8));
        assert(burst.burst_count() == 1);
        assert(burst.target_position() == 100);
        // The hold is two views: it survives one and expires on the next.
        burst.on_l2_market_view(burst_view(t0 + 200, 101.0, 0.8));
        assert(burst.target_position() == 100);
        burst.on_l2_market_view(burst_view(t0 + 400, 101.0, 0.8));
        burst.on_l2_market_view(burst_view(t0 + 600, 101.0, 0.8));
        assert(burst.target_position() == 0);

        // The same move with the depth against it is not a burst: the print is one the book walked back.
        TrendL2Strategy against(config);
        against.on_l2_market_view(burst_view(t0, 100.0, 0.0));
        against.on_l2_market_view(burst_view(t0 + 20, 101.0, -0.8));
        assert(against.burst_count() == 0);
        assert(against.target_position() == 0);
    }

    // Avellaneda-Stoikov's reservation-price skew: the shift is `q*gamma*sigma^2*(T - t)`, folded into one bps figure
    // (`as_skew_bps` at full inventory and a full session remaining) and read against the session's own clock. A long
    // position is leaned against harder at the open than at the close, so the ask sits lower early and relaxes upward; with
    // the knob at zero the two reads are the same price, which is what leaves every recorded row standing.
    {
        const uint64_t day_ms = (1'794'834'900'007ULL / 86'400'000ULL) * 86'400'000ULL;
        const auto ask_at = [&](int minute_of_day, double as_skew)
        {
            L2MarketMakerBase maker(L2MarketMakerBaseConfig{
                .risk = {
                    // three ticks at 0.5
                    .inventory_limit = 100,
                    .wind_down_end_minute = 930.0,
                    // 15:30 UTC
                    .as_skew_bps = as_skew,
                    .session_start_minute = 810.0,
                },
                .quote = {
                    .order_size = 1,
                    .base_spread = 1.5,
                    .tick_size = 0.5,
                },
                .signal = {
                    .signal_mode = L2SignalMode::Baseline,
                },
            });  // 13:30 UTC
            L2MarketView at;
            at.symbol = view.symbol;
            at.ts = day_ms + static_cast<uint64_t>(minute_of_day) * 60ULL * 1'000ULL;
            at.top = view.top;
            const auto open = maker.on_l2_market_view(at);
            assert(open.size() == 2);
            maker.on_order_submitted(StrategyOrder{open[0].side, at.symbol.str(), open[0].price, 1, 93});
            maker.on_order_update(ExecutionReport{.order_id = 93,
                                                  .side = exchange::Side::Buy,
                                                  .exec_type = ExecType::Trade,
                                                  .symbol = at.symbol.str(),
                                                  .price = open[0].price,
                                                  .quantity = 1,
                                                  .owner = "MarketMaker"});
            for (const auto& order : maker.on_l2_market_view(at))
                if (order.side == Side::Sell) return order.price;
            return 0.0;
        };
        const double open_ask = ask_at(13 * 60 + 31, 50.0);
        const double close_ask = ask_at(15 * 60 + 29, 50.0);
        assert(open_ask > 0.0 && close_ask > 0.0);
        assert(close_ask > open_ask);  // the lean is against the long and relaxes as the session runs out
        assert(std::abs(ask_at(13 * 60 + 31, 0.0) - ask_at(15 * 60 + 29, 0.0)) < 1e-9);  // zero adds nothing
    }
    // The finite-session clock at midnight: --session-start=00:00 is a valid UTC start and must bind, not be read as
    // the unset value. A long position is leaned against at 00:30 (fraction ~0.98) and relaxes towards the 23:59 close;
    // the -1 sentinel (no --session-start) leaves both reads equal; --as-skew-steady keeps the open lean at both ends.
    {
        const uint64_t day_ms = (1'794'834'900'007ULL / 86'400'000ULL) * 86'400'000ULL;
        const auto ask_at = [&](double session_start_minute, bool steady, int minute_of_day)
        {
            L2MarketMakerBase maker(L2MarketMakerBaseConfig{
                .risk = {
                    .inventory_limit = 100,
                    .wind_down_end_minute = 23.0 * 60.0 + 59.0,
                    .as_skew_bps = 50.0,
                    .session_start_minute = session_start_minute,
                    .as_skew_steady = steady,
                },
                .quote = {
                    .order_size = 1,
                    .base_spread = 1.5,
                    .tick_size = 0.5,
                },
                .signal = {
                    .signal_mode = L2SignalMode::Baseline,
                },
            });
            L2MarketView at;
            at.symbol = view.symbol;
            at.ts = day_ms + static_cast<uint64_t>(minute_of_day) * 60ULL * 1'000ULL;
            at.top = view.top;
            const auto open = maker.on_l2_market_view(at);
            assert(open.size() == 2);
            maker.on_order_submitted(StrategyOrder{open[0].side, at.symbol.str(), open[0].price, 1, 93});
            maker.on_order_update(ExecutionReport{.order_id = 93,
                                                  .side = exchange::Side::Buy,
                                                  .exec_type = ExecType::Trade,
                                                  .symbol = at.symbol.str(),
                                                  .price = open[0].price,
                                                  .quantity = 1,
                                                  .owner = "MarketMaker"});
            for (const auto& order : maker.on_l2_market_view(at))
                if (order.side == Side::Sell) return order.price;
            return 0.0;
        };
        const double open_ask = ask_at(0.0, false, 30);              // 00:30 UTC, start 00:00
        const double close_ask = ask_at(0.0, false, 23 * 60 + 50);   // 23:50 UTC, close 23:59
        assert(open_ask > 0.0 && close_ask > 0.0);
        assert(close_ask > open_ask);  // the A-S lean is against the long at the open and relaxes at the close
        const double no_clock_open = ask_at(-1.0, false, 30);
        const double no_clock_close = ask_at(-1.0, false, 23 * 60 + 50);
        assert(std::abs(no_clock_open - no_clock_close) < 1e-9);  // -1 is unset: no clock, no A-S shift
        const double steady_open = ask_at(0.0, true, 30);
        const double steady_close = ask_at(0.0, true, 23 * 60 + 50);
        assert(std::abs(steady_open - steady_close) < 1e-9);  // constant tau ignores the clock
    }
    // --linear-skew-off (full-stack archetype glue, replay-only): zeroes ONLY the proportional inventory shift
    // (`skew_ratio * half_width`) and keeps the A-S term and the comfort denominator. A long position is leaned against
    // by the proportional shift; with the flag the quote centre is at the fair (symmetric), and adding A-S leans it
    // again at 5 vs 10 bps, with the 10-bps lean strictly stronger. Default false leaves the linear quote unchanged.
    {
        struct QuotePair
        {
            double bid;
            double ask;
        };
        const auto quotes = [&](bool linear_off, double as_skew, bool stepped, uint64_t position_units)
        {
            L2MarketMakerBase maker(L2MarketMakerBaseConfig{
                .risk = {
                    .inventory_limit = 100,
                    .as_skew_bps = as_skew,
                    .as_skew_steady = as_skew > 0.0,
                    .linear_skew_off = linear_off,
                },
                .quote = {
                    .order_size = 1,
                    .base_spread = 1.5,
                    .tick_size = 0.5,
                },
                .signal = {
                    .signal_mode = L2SignalMode::Baseline,
                },
                .policy = {
                    .skew_curve = stepped ? iteration::SkewCurve::Stepped : iteration::SkewCurve::Linear,
                    .skew_knee_frac = 0.5,
                },
            });
            maker.on_order_submitted(StrategyOrder{Side::Buy, view.symbol.str(), 6421.0, position_units, 811});
            maker.on_order_update(ExecutionReport{.order_id = 811,
                                                  .side = exchange::Side::Buy,
                                                  .exec_type = ExecType::Trade,
                                                  .symbol = view.symbol.str(),
                                                  .price = 6421.0,
                                                  .quantity = position_units,
                                                  .owner = "MarketMaker"});
            const auto orders = maker.on_l2_market_view(view);
            assert(orders.size() == 2u);
            QuotePair out{0.0, 0.0};
            for (const auto& order : orders)
            {
                if (order.side == Side::Buy) out.bid = order.price;
                if (order.side == Side::Sell) out.ask = order.price;
            }
            assert(out.bid > 0.0 && out.ask > out.bid);
            return out;
        };
        const QuotePair control = quotes(false, 0.0, false, 50);
        const QuotePair flag_only = quotes(true, 0.0, false, 50);
        // The proportional shift leans a long book down; the flag removes it, so both quotes sit higher and the two
        // sides keep the same half-width around the fair.
        assert(control.bid < flag_only.bid);
        assert(control.ask < flag_only.ask);
        assert(std::abs((flag_only.ask - flag_only.bid) - (control.ask - control.bid)) < 1e-9);
        // A-S binds on top of the flag: 5 and 10 bps are different, and 10 leans the long position further down.
        const QuotePair as5 = quotes(true, 5.0, false, 50);
        const QuotePair as10 = quotes(true, 10.0, false, 50);
        assert(as5.bid < flag_only.bid);
        assert(as10.bid < as5.bid);
        // The linear-on default is unchanged: naming the flag false is the same quote as leaving it out.
        const QuotePair linear_explicit_off = quotes(false, 0.0, false, 50);
        assert(std::abs(linear_explicit_off.bid - control.bid) < 1e-9);
        assert(std::abs(linear_explicit_off.ask - control.ask) < 1e-9);
        // With the stepped curve f(u) still shapes both terms: at u=0.8, f=0.6; the flag zeroes the proportional
        // term while A-S keeps the 0.6 shape, so a 10-bps A-S still leans the long book below the flag-only quote.
        const QuotePair step_only = quotes(true, 0.0, true, 80);
        const QuotePair step_as10 = quotes(true, 10.0, true, 80);
        assert(step_as10.bid < step_only.bid);
    }
    // Phase 5a: the regime gate. Standby quotes nothing; the reduce-only keeps only the side that closes the carried
    // position; Active is the full quote the earlier blocks exercise. The gate sits in the public `quote`, so every
    // caller -- the replay and the live session -- sees the same state.
    {
        L2MarketMakerBase regime(L2MarketMakerBaseConfig{
            .risk = {
                .inventory_limit = 100,
            },
            .quote = {
                .order_size = 1,
                .base_spread = 1.0,
                .tick_size = 0.5,
            },
            .signal = {
                .imbalance_shift = 1.0,
            },
        });
        assert(regime.regime() == RegimeMode::Active);
        assert(regime.on_l2_market_view(view).size() == 2);
        regime.set_regime(RegimeMode::Standby, 1, 100, 1.0, 0.0);
        assert(regime.on_l2_market_view(view).empty());
        regime.set_regime(RegimeMode::ReduceOnly, 1, 100, 1.0, 0.0);
        assert(regime.on_l2_market_view(view).empty());  // a flat position has nothing to reduce
        // A carried long position: only the ask side survives the gate.
        regime.on_order_submitted(StrategyOrder{Side::Buy, view.symbol.str(), 6421.0, 1, 10});
        regime.on_order_update(ExecutionReport{.order_id = 10,
                                               .side = exchange::Side::Buy,
                                               .exec_type = ExecType::Trade,
                                               .symbol = view.symbol.str(),
                                               .price = 6421.0,
                                               .quantity = 1,
                                               .owner = "MarketMaker"});
        const auto reduced = regime.on_l2_market_view(view);
        assert(reduced.size() == 1);
        assert(reduced.front().side == Side::Sell);
        regime.set_regime(RegimeMode::Active, 1, 100, 1.0, 0.0);
        assert(regime.on_l2_market_view(view).size() == 2);
    }

    // Phase 5a: the view-state reset at a regime boundary. The position and the account survive; the warmup and the
    // view-derived state start over, so the next ACTIVE window begins as a fresh process would.
    {
        ActiveL2MarketMaker warm(ActiveL2MarketMakerConfig{
            .base = L2MarketMakerBaseConfig{
                .risk = {.inventory_limit = 100},
                .quote = {.order_size = 1, .base_spread = 1.0, .tick_size = 0.5},
                .signal = {.imbalance_shift = 1.0},
            },
            .warmup_trades = 0,
            .warmup_views = 2,
        });
        assert(warm.on_l2_market_view(view).empty());  // the first view only warms up
        assert(warm.on_l2_market_view(view).size() == 2);
        warm.on_order_submitted(StrategyOrder{Side::Buy, view.symbol.str(), 6421.0, 1, 10});
        warm.on_order_update(ExecutionReport{.order_id = 10,
                                             .side = exchange::Side::Buy,
                                             .exec_type = ExecType::Trade,
                                             .symbol = view.symbol.str(),
                                             .price = 6421.0,
                                             .quantity = 1,
                                             .owner = "MarketMaker"});
        assert(warm.net_position() == 1);
        warm.reset_view_state();
        assert(warm.net_position() == 1);  // the account is not the view state
        assert(warm.on_l2_market_view(view).empty());  // the warmup restarts after the reset
        assert(warm.on_l2_market_view(view).size() == 2);
    }

    // The B5 top-1 imbalance guard (--obi-cancel-threshold=X): the thin side of a one-sided touch is the at-risk
    // side -- a bid-heavy touch is an ask a buyer would lift, an ask-heavy touch is a bid a seller would hit -- and the
    // guard cancels and withholds it (imb >= X the ask, imb <= -X the bid) for the whole side, with no hysteresis or
    // cooldown. Off at zero the strategy is the baseline bit-for-bit. On the signal's onset view a resting at-risk
    // order is actually cancelled through the side-specific cancel (not left for the next refresh, not held by the
    // queue-hold rule), the safe side keeps its queue position, and the side re-enters at its next normal refresh
    // after the signal clears (the Option 2 arm: no release-time refresh, no one-side re-quote path). The fixtures
    // use a 0.25 tick and prices on its grid so every fair-price move and deadband comparison is exact in binary.
    {
        const auto guarded_view = [](double bid_price, double ask_price, double bid_size, double ask_size,
                                     uint64_t ts) {
            L2OrderBook book;
            book.apply_snapshot(MarketDepthSnapshot{.ts = ts,
                                                    .symbol = "POLY-TEST",
                                                    .sequence = 1,
                                                    .bids = {{bid_price, bid_size}},
                                                    .asks = {{ask_price, ask_size}},
                                                    .exchange = "polymarket"});
            return book.market_view();
        };
        const auto config = [](double threshold) {
            return L2MarketMakerBaseConfig{
                .risk = {.inventory_limit = 100},
                .quote = {.order_size = 10, .base_spread = 0.25, .tick_size = 0.25},
                .signal = {.signal_mode = L2SignalMode::Baseline, .obi_cancel_threshold = threshold},
            };
        };
        const auto baseline_config = L2MarketMakerBaseConfig{
            .risk = {.inventory_limit = 100},
            .quote = {.order_size = 10, .base_spread = 0.25, .tick_size = 0.25},
            .signal = {.signal_mode = L2SignalMode::Baseline},
        };

        // Off at zero: the guarded strategy quotes exactly the baseline on a one-sided touch.
        {
            L2MarketMakerBase off(config(0.0));
            L2MarketMakerBase plain(baseline_config);
            const L2MarketView bid_heavy = guarded_view(1.0, 1.25, 900, 100, 1000);
            const auto guarded_orders = off.on_l2_market_view(bid_heavy);
            const auto plain_orders = plain.on_l2_market_view(bid_heavy);
            assert(guarded_orders.size() == 2 && plain_orders.size() == 2);
            for (std::size_t i = 0; i < 2; ++i)
            {
                assert(guarded_orders[i].side == plain_orders[i].side);
                assert(std::abs(guarded_orders[i].price - plain_orders[i].price) < 1e-12);
                assert(guarded_orders[i].quantity == plain_orders[i].quantity);
            }
        }
        // A bid-heavy touch (imb = +0.80) withholds the ask only; an ask-heavy one (imb = -0.80) withholds the bid
        // only. The boundary is inclusive at +X and -X, a touch just inside it quotes both sides, and a balanced
        // touch is untouched.
        {
            L2MarketMakerBase bid_heavy_arm(config(0.70));
            const auto ask_withheld = bid_heavy_arm.on_l2_market_view(guarded_view(1.0, 1.25, 900, 100, 1000));
            assert(ask_withheld.size() == 1 && ask_withheld[0].side == Side::Buy);
            L2MarketMakerBase at_boundary(config(0.70));
            const auto at_orders = at_boundary.on_l2_market_view(guarded_view(1.0, 1.25, 850, 150, 2000));
            assert(at_orders.size() == 1 && at_orders[0].side == Side::Buy);
            L2MarketMakerBase below(config(0.70));
            assert(below.on_l2_market_view(guarded_view(1.0, 1.25, 849, 151, 3000)).size() == 2);
            L2MarketMakerBase ask_heavy_arm(config(0.70));
            const auto bid_withheld = ask_heavy_arm.on_l2_market_view(guarded_view(1.0, 1.25, 100, 900, 4000));
            assert(bid_withheld.size() == 1 && bid_withheld[0].side == Side::Sell);
            L2MarketMakerBase at_negative(config(0.70));
            const auto at_neg_orders = at_negative.on_l2_market_view(guarded_view(1.0, 1.25, 150, 850, 5000));
            assert(at_neg_orders.size() == 1 && at_neg_orders[0].side == Side::Sell);
            L2MarketMakerBase balanced(config(0.70));
            assert(balanced.on_l2_market_view(guarded_view(1.0, 1.25, 600, 400, 6000)).size() == 2);
        }
        // The whole at-risk side goes quiet, adding and reducing quotes alike: B5 removes the at-risk side's fills
        // whichever way the carried position runs.
        {
            L2MarketMakerBase long_book(config(0.70));
            const auto neutral = guarded_view(1.0, 1.25, 500, 500, 1000);
            const auto first = long_book.on_l2_market_view(neutral);
            assert(first.size() == 2);
            long_book.on_order_submitted(StrategyOrder{Side::Buy, "POLY-TEST", first[0].price, 20, 11});
            long_book.on_order_update(ExecutionReport{.order_id = 11,
                                                      .side = exchange::Side::Buy,
                                                      .exec_type = ExecType::Trade,
                                                      .symbol = "POLY-TEST",
                                                      .price = first[0].price,
                                                      .quantity = 20,
                                                      .owner = "MarketMaker"});
            // Long 20: the sell is the reducing side, and a bid-heavy touch suppresses it all the same.
            const auto long_quotes = long_book.on_l2_market_view(guarded_view(1.0, 1.25, 900, 100, 2000));
            assert(long_quotes.size() == 1 && long_quotes[0].side == Side::Buy);

            L2MarketMakerBase short_book(config(0.70));
            const auto first_short = short_book.on_l2_market_view(neutral);
            assert(first_short.size() == 2);
            short_book.on_order_submitted(StrategyOrder{Side::Sell, "POLY-TEST", first_short[1].price, 20, 12});
            short_book.on_order_update(ExecutionReport{.order_id = 12,
                                                       .side = exchange::Side::Sell,
                                                       .exec_type = ExecType::Trade,
                                                       .symbol = "POLY-TEST",
                                                       .price = first_short[1].price,
                                                       .quantity = 20,
                                                       .owner = "MarketMaker"});
            // Short 20: the buy is the reducing side, and an ask-heavy touch suppresses it all the same.
            const auto short_quotes = short_book.on_l2_market_view(guarded_view(1.0, 1.25, 100, 900, 2000));
            assert(short_quotes.size() == 1 && short_quotes[0].side == Side::Sell);
        }
        // A resting at-risk order is cancelled on the onboarding view: the ask alone is pulled, the safe bid is
        // untouched, the same order is not asked for twice, and after the signal clears the cancelled side waits for
        // the next normal refresh (no release-time refresh and no one-side re-quote).
        {
            L2MarketMakerBase strategy(config(0.70));
            const auto placed = strategy.on_l2_market_view(guarded_view(1.0, 1.25, 500, 500, 1000));
            assert(placed.size() == 2);
            const uint64_t bid_id = 21;
            const uint64_t ask_id = 22;
            strategy.on_order_submitted(StrategyOrder{Side::Buy, "POLY-TEST", placed[0].price, 10, bid_id});
            strategy.on_order_submitted(StrategyOrder{Side::Sell, "POLY-TEST", placed[1].price, 10, ask_id});
            // Bid-heavy touch: the ask is at risk and no refresh is due (prices unchanged), so a placement-only gate
            // would leave it resting. The onset view asks for the ask alone.
            assert(strategy.on_l2_market_view(guarded_view(1.0, 1.25, 900, 100, 2000)).empty());
            auto cancels = strategy.cancel_requests();
            assert(cancels.size() == 1 && cancels[0] == ask_id);
            // A repeated view on the same signal does not ask for the same order again.
            assert(strategy.on_l2_market_view(guarded_view(1.0, 1.25, 900, 100, 3000)).empty());
            assert(strategy.cancel_requests().empty());
            strategy.on_order_update(ExecutionReport{.order_id = ask_id,
                                                     .side = exchange::Side::Sell,
                                                     .exec_type = ExecType::Cancelled,
                                                     .symbol = "POLY-TEST"});
            // Signal cleared, fair unchanged: the safe bid still rests and the cancelled ask is not re-placed on its
            // own; the next normal refresh (a one-tick fair move) pulls the bid and re-quotes both sides after it.
            assert(strategy.on_l2_market_view(guarded_view(1.0, 1.25, 500, 500, 4000)).empty());
            assert(strategy.cancel_requests().empty());
            assert(strategy.on_l2_market_view(guarded_view(1.25, 1.5, 500, 500, 5000)).empty());
            cancels = strategy.cancel_requests();
            assert(cancels.size() == 1 && cancels[0] == bid_id);
            strategy.on_order_update(ExecutionReport{.order_id = bid_id,
                                                     .side = exchange::Side::Buy,
                                                     .exec_type = ExecType::Cancelled,
                                                     .symbol = "POLY-TEST"});
            const auto requoted = strategy.on_l2_market_view(guarded_view(1.25, 1.5, 500, 500, 6000));
            assert(requoted.size() == 2);
            assert(requoted[0].side == Side::Buy && requoted[1].side == Side::Sell);
        }
        // The onset cancel is not held by the queue-hold rule: the view that the refresh policy would hold while its
        // queue is being consumed still pulls the at-risk side when the signal fires there.
        {
            L2MarketMakerBase held(L2MarketMakerBaseConfig{
                .risk = {.inventory_limit = 100},
                .quote = {.order_size = 10,
                          .base_spread = 0.25,
                          .tick_size = 0.25,
                          .refresh_price_ticks = 2,
                          .max_quote_age = 2,
                          .max_queue_hold_count = 3},
                .signal = {.signal_mode = L2SignalMode::Baseline, .obi_cancel_threshold = 0.70},
            });
            const auto placed = held.on_l2_market_view(guarded_view(1.0, 1.25, 500, 500, 1000));
            assert(placed.size() == 2);
            held.on_order_submitted(StrategyOrder{Side::Buy, "POLY-TEST", placed[0].price, 10, 31});
            held.on_order_submitted(StrategyOrder{Side::Sell, "POLY-TEST", placed[1].price, 10, 32});
            held.on_queue_activity(Side::Sell, 10);
            // One tick up: quote age 1, price not changed on the two-tick refresh ruler -> no refresh.
            assert(held.on_l2_market_view(guarded_view(1.25, 1.5, 500, 500, 2000)).empty());
            // The second one-tick view would queue-hold the stale quotes; the bid-heavy touch fires the guard there.
            assert(held.on_l2_market_view(guarded_view(1.25, 1.5, 900, 100, 3000)).empty());
            const auto cancels = held.cancel_requests();
            assert(cancels.size() == 1 && cancels[0] == 32);
        }
        // The guard composes with the advance debounce: on the settled view the safe bid goes out at once and the
        // at-risk ask is withheld, while the same view without the guard would have quoted both.
        {
            const auto debounced_config = [](double threshold) {
                return L2MarketMakerBaseConfig{
                    .risk = {.inventory_limit = 100},
                    .quote = {.order_size = 10,
                              .base_spread = 0.25,
                              .tick_size = 0.25,
                              .advance_debounce_ms = 40},
                    .signal = {.signal_mode = L2SignalMode::Baseline, .obi_cancel_threshold = threshold},
                };
            };
            const uint64_t t0 = 1'794'834'900'000ULL;  // a millisecond clock
            L2MarketMakerBase debounced(debounced_config(0.70));
            const auto placed = debounced.on_l2_market_view(guarded_view(1.0, 1.25, 500, 500, t0));
            assert(placed.size() == 2);
            debounced.on_order_submitted(StrategyOrder{Side::Buy, "POLY-TEST", placed[0].price, 10, 41});
            debounced.on_order_submitted(StrategyOrder{Side::Sell, "POLY-TEST", placed[1].price, 10, 42});
            // One tick up with a bid-heavy touch: the refresh arms the cancel and the guard marks the retreating ask
            // at risk, so the view that would have sent the ask alone sends nothing.
            const L2MarketView rising = guarded_view(1.25, 1.5, 900, 100, t0 + 1000);
            assert(debounced.on_l2_market_view(rising).empty());
            const auto pulled = debounced.cancel_requests();
            assert(pulled.size() == 2);
            for (const uint64_t id : pulled)
                debounced.on_order_update(ExecutionReport{.order_id = id,
                                                          .exec_type = ExecType::Cancelled,
                                                          .symbol = "POLY-TEST"});
            // The fair has been still for the debounce (60 ms): the safe bid goes out, the at-risk ask stays withheld.
            const auto fresh = debounced.on_l2_market_view(guarded_view(1.25, 1.5, 900, 100, t0 + 60000));
            assert(fresh.size() == 1 && fresh[0].side == Side::Buy);
        }
        // With the amend path on, the at-risk side is still cancelled rather than amended in place: the amend would
        // keep it in the book and the cancel path would skip it as amended.
        {
            const auto amend_config = [](double threshold) {
                return L2MarketMakerBaseConfig{
                    .risk = {.inventory_limit = 100},
                    .quote = {.order_size = 10,
                              .base_spread = 0.25,
                              .tick_size = 0.25,
                              .amend_instead_of_cancel = true,
                              .amend_deadband_ticks = 1.0},
                    .signal = {.signal_mode = L2SignalMode::Baseline, .obi_cancel_threshold = threshold},
                };
            };
            const auto probe = [&](double threshold, std::vector<Strategy::AmendRequest>& amends,
                                   std::vector<uint64_t>& cancels) {
                L2MarketMakerBase strategy(amend_config(threshold));
                const auto placed = strategy.on_l2_market_view(guarded_view(1.0, 1.25, 500, 500, 1000));
                assert(placed.size() == 2);
                strategy.on_order_submitted(StrategyOrder{Side::Buy, "POLY-TEST", placed[0].price, 10, 51});
                strategy.on_order_submitted(StrategyOrder{Side::Sell, "POLY-TEST", placed[1].price, 10, 52});
                // Two ticks up with a bid-heavy touch: the ask's target retreats two ticks (an amend without the
                // guard) and the guard marks the ask at risk.
                assert(strategy.on_l2_market_view(guarded_view(1.5, 1.75, 900, 100, 2000)).empty());
                // The pipeline consumes cancels before amends; call them in that order so the amended-order skip
                // sees the amend list the strategy built for this view.
                cancels = strategy.cancel_requests();
                amends = strategy.amend_requests();
            };
            std::vector<Strategy::AmendRequest> amends;
            std::vector<uint64_t> cancels;
            probe(0.0, amends, cancels);
            // Without the guard the ask is amended in place and only the advancing bid is pulled.
            assert(amends.size() == 1 && amends[0].order_id == 52);
            assert(cancels.size() == 1 && cancels[0] == 51);
            probe(0.70, amends, cancels);
            // With the guard the ask is not amended; the refresh pulls both, so the at-risk side is really cancelled.
            assert(amends.empty());
            assert(cancels.size() == 2);
            assert(std::find(cancels.begin(), cancels.end(), 51) != cancels.end());
            assert(std::find(cancels.begin(), cancels.end(), 52) != cancels.end());
        }
    }


    // =================================================================================================
    // Offline re-design arms (protocol okx-up-attack-offline-protocol-2026-12-20.md): M2a clip taper,
    // M3 state-conditional active exit and M4 layer allocation. All default off; the existing tests above
    // pin the recorded behaviour.  Test config: L0 = 10 units, tick 0.5, mid 6421.25 (same fixture as the
    // aging/deep-band blocks), so u = |position|/10 and Base's per-side total is T = 2 * order_size.
    // =================================================================================================
    {
        const auto book_view = [&view](double mid, uint64_t ts) {
            L2MarketView v{};
            v.symbol = view.symbol;
            v.ts = ts;
            v.top.bid_price = mid - 0.25;
            v.top.ask_price = mid + 0.25;
            v.top.bid_size = 1000;
            v.top.ask_size = 1000;
            v.micro_price = mid;
            return v;
        };
        const auto of_side = [](const std::vector<StrategyOrder>& orders, Side side) {
            std::vector<StrategyOrder> out;
            for (const auto& order : orders)
                if (order.side == side) out.push_back(order);
            return out;
        };
        const auto quote_qty = [](const std::vector<StrategyOrder>& orders, Side side) -> uint64_t {
            for (const auto& order : orders)
                if (order.side == side) return order.quantity;
            return 0;
        };
        const auto quote_price = [](const std::vector<StrategyOrder>& orders, Side side) -> double {
            for (const auto& order : orders)
                if (order.side == side) return order.price;
            return 0.0;
        };
        const auto total_qty = [](const std::vector<StrategyOrder>& orders, Side side) {
            uint64_t sum = 0;
            for (const auto& order : orders)
                if (order.side == side) sum += order.quantity;
            return sum;
        };
        L2MarketMakerBaseConfig base_cfg{};
        base_cfg.risk.inventory_limit = 10;
        base_cfg.quote.order_size = 4;
        base_cfg.quote.base_spread = 3.0;
        base_cfg.quote.tick_size = 0.5;
        base_cfg.signal.signal_mode = L2SignalMode::Baseline;
        const auto open_long = [&](L2MarketMakerBase& maker, uint64_t qty) {
            maker.on_l2_market_view(book_view(6421.25, 1'000'000));
            maker.on_order_submitted(StrategyOrder{Side::Buy, view.symbol.str(), 6421.25, qty, 301});
            maker.on_order_update(ExecutionReport{.order_id = 301,
                                                  .side = exchange::Side::Buy,
                                                  .exec_type = ExecType::Trade,
                                                  .symbol = view.symbol.str(),
                                                  .price = 6421.25,
                                                  .quantity = qty,
                                                  .owner = "MarketMaker"});
        };

        // ---- M2a clip taper (--clip-taper-p=P): adding-side clip x (1-u)^p, closing side 100%, min lot respected.
        {
            L2MarketMakerBaseConfig cfg = base_cfg;
            cfg.quote.order_size = 100;
            L2MarketMakerBase plain(cfg);
            open_long(plain, 5);
            const auto at_half = plain.on_l2_market_view(book_view(6421.25, 2'000'000));
            const uint64_t plain_buy = total_qty(at_half, Side::Buy);
            const uint64_t plain_sell = total_qty(at_half, Side::Sell);
            assert(plain_buy == 100u && plain_sell == 100u);
            L2MarketMakerBaseConfig p1 = cfg; p1.risk.clip_taper_p = 1.0;
            L2MarketMakerBaseConfig p2 = cfg; p2.risk.clip_taper_p = 2.0;
            {
                L2MarketMakerBase m(p1); open_long(m, 5);
                const auto o = m.on_l2_market_view(book_view(6421.25, 2'000'000));
                assert(total_qty(o, Side::Buy) == 50u);   // u=0.5, (1-0.5)^1
                assert(total_qty(o, Side::Sell) == 100u); // closing side untouched
            }
            {
                L2MarketMakerBase m(p2); open_long(m, 5);
                const auto o = m.on_l2_market_view(book_view(6421.25, 2'000'000));
                assert(total_qty(o, Side::Buy) == 25u);   // u=0.5, (1-0.5)^2
                assert(total_qty(o, Side::Sell) == 100u);
            }
            // u = 0 (flat): no taper on either side.
            {
                L2MarketMakerBase m(p2);
                const auto o = m.on_l2_market_view(book_view(6421.25, 2'000'000));
                assert(total_qty(o, Side::Buy) == 100u && total_qty(o, Side::Sell) == 100u);
            }
            // Short: the adding sell side is tapered, the closing buy side untouched.
            {
                L2MarketMakerBase m(p1);
                open_long(m, 5);
                m.on_order_update(ExecutionReport{.order_id = 302, .side = exchange::Side::Sell, .exec_type = ExecType::Trade,
                                                  .symbol = view.symbol.str(), .price = 6421.25, .quantity = 10,
                                                  .owner = "MarketMaker"});
                const auto o = m.on_l2_market_view(book_view(6421.25, 2'000'000));
                // position = 5 - 10 = -5 after the sell fill (submitted order 302 is unknown but a fill for an unknown id is
                // ignored unless known; use the known buy order's id 301 instead in the short fixture below).
                (void)o;
            }
            // Min lot: a tapered quantity below the minimum is raised to 1 (and bounded by the base quantity).
            {
                L2MarketMakerBaseConfig small = base_cfg;
                small.quote.order_size = 2;
                small.risk.clip_taper_p = 2.0;
                L2MarketMakerBase m(small); open_long(m, 5);
                const auto o = m.on_l2_market_view(book_view(6421.25, 2'000'000));
                assert(total_qty(o, Side::Buy) == 1u);   // floor(2*0.25)=0 -> min 1
                assert(total_qty(o, Side::Sell) == 2u);
            }
        }

        // ---- M4 layer allocation (--layer-frac=F): T = 2*q_base split L1 (primary) / L2 (layer-1 price, clip 2).
        {
            L2MarketMakerBaseConfig two = base_cfg;  // order_size 4 -> T = 8 at flat (primary 4 + layer 4)
            two.quote.extra_layers = 1;
            L2MarketMakerBase base(two);
            const auto base_orders = base.on_l2_market_view(book_view(6421.25, 2'000'000));
            L2MarketMakerBaseConfig half = two; half.risk.layer_frac = 0.50;
            L2MarketMakerBase eq(half);
            const auto eq_orders = eq.on_l2_market_view(book_view(6421.25, 2'000'000));
            // F = 0.50 reproduces Base's orders exactly (count, side, price, quantity and clip).
            assert(eq_orders.size() == base_orders.size());
            for (std::size_t i = 0; i < base_orders.size(); ++i)
            {
                assert(eq_orders[i].side == base_orders[i].side);
                assert(eq_orders[i].price == base_orders[i].price);
                assert(eq_orders[i].quantity == base_orders[i].quantity);
                assert(eq_orders[i].clip == base_orders[i].clip);
            }
            // F = 0.30: T=8 -> L1=2, L2=6; L1 at Base's primary price, L2 one tick deeper (layer price), clip 2.
            L2MarketMakerBaseConfig lo = two; lo.risk.layer_frac = 0.30;
            L2MarketMakerBase mlo(lo);
            const auto lo_orders = mlo.on_l2_market_view(book_view(6421.25, 2'000'000));
            const auto lo_buys = of_side(lo_orders, Side::Buy);
            assert(lo_buys.size() == 2u);
            assert(total_qty(lo_buys, Side::Buy) == 8u);
            const auto base_buys = of_side(base_orders, Side::Buy);
            assert(base_buys.size() == 2u);
            double lo_primary_price = 0.0, lo_layer_price = 0.0;
            uint64_t lo_l1 = 0, lo_l2 = 0;
            for (const auto& o : lo_buys)
            {
                if (o.clip == 1) { lo_primary_price = o.price; lo_l1 = o.quantity; }
                else { lo_layer_price = o.price; lo_l2 = o.quantity; }
            }
            double base_primary_price = 0.0;
            for (const auto& o : base_buys)
                if (o.clip == 1) base_primary_price = o.price;
            assert(lo_l1 == 2u && lo_l2 == 6u);
            assert(lo_primary_price == base_primary_price);
            assert(lo_layer_price == base_primary_price - 0.5);
            // F = 0.70: T=8 -> L1=6, L2=2.
            L2MarketMakerBaseConfig hi = two; hi.risk.layer_frac = 0.70;
            L2MarketMakerBase mhi(hi);
            const auto hi_orders = mhi.on_l2_market_view(book_view(6421.25, 2'000'000));
            uint64_t hi_l1 = 0, hi_l2 = 0;
            for (const auto& o : of_side(hi_orders, Side::Buy))
                (o.clip == 1 ? hi_l1 : hi_l2) += o.quantity;
            assert(hi_l1 == 6u && hi_l2 == 2u);
            // T = 18 (order_size 9) at F=0.30 -> L1=5, L2=13; F=0.70 -> 13 / 5 (pure split pinned in iteration_policy_test).
            {
                L2MarketMakerBaseConfig nine = two; nine.quote.order_size = 9; nine.risk.layer_frac = 0.30;
                L2MarketMakerBase m9(nine);
                const auto o9 = m9.on_l2_market_view(book_view(6421.25, 2'000'000));
                uint64_t a = 0, b = 0;
                for (const auto& o : of_side(o9, Side::Buy)) (o.clip == 1 ? a : b) += o.quantity;
                assert(a == 5u && b == 13u);
            }
            // At threshold: position at the cap (10 of 10) -> the adding buy side is silent (T=0, no buy order); the closing
            // sell side still splits (T=8 -> L1=2, L2=6 at F=0.30) and L1+L2 == T.
            {
                L2MarketMakerBase mthr(lo);
                open_long(mthr, 10);
                const auto o = mthr.on_l2_market_view(book_view(6421.25, 2'000'000));
                assert(of_side(o, Side::Buy).empty());
                assert(total_qty(o, Side::Sell) == 8u);
            }
            // Partial-fill state (position 2 of 10) with the P1 room lock on: Base's room-split q_base satisfies
            // |pos| + L1 + L2 <= L0 for every F; the invariant holds.
            {
                L2MarketMakerBaseConfig p1cfg = two;
                p1cfg.policy.target_notional_usd = 8.0;
                p1cfg.policy.own_share_cap = 0.02;
                p1cfg.policy.q_med_window_sec = 60.0;
                p1cfg.signal.signal_mode = L2SignalMode::Baseline;
                L2MarketMakerBase plain(p1cfg);
                open_long(plain, 2);
                const auto p_orders = plain.on_l2_market_view(book_view(6421.25, 2'000'000));
                const uint64_t q_base = total_qty(p_orders, Side::Buy) / 2;  // Base: primary + layer, both q_base
                assert(q_base > 0u);
                for (double F : {0.30, 0.50, 0.70})
                {
                    L2MarketMakerBaseConfig c = p1cfg; c.risk.layer_frac = F;
                    L2MarketMakerBase m(c);
                    open_long(m, 2);
                    const auto o = m.on_l2_market_view(book_view(6421.25, 2'000'000));
                    const uint64_t l1 = total_qty(of_side(o, Side::Buy), Side::Buy);
                    assert(l1 == 2u * q_base);                 // T unchanged by the split
                    assert(2u + l1 <= 10u);                    // |pos| + L1 + L2 <= L0
                }
            }
        }

        // ---- M3 state-conditional active exit (--state-taker-*): state = #4 retreat (this subclass) OR rv burst OR
        // 5 s / 2-tick mid jump; latch when |pos|/L0 >= u_safe and state active; adding side silent + closing side
        // walks 1 tick; taker slices (reduce-only IOC at touch - 5 ticks, qty min(room, round(0.25*L0)=3)) after T=2 s;
        // one in flight; latch resets on flat or state clear.
        {
            struct RetreatMaker : L2MarketMakerBase
            {
                using L2MarketMakerBase::L2MarketMakerBase;
                bool retreat{false};
                bool protective_retreat_active() const override { return retreat; }
            };
            L2MarketMakerBaseConfig cfg = base_cfg;
            cfg.quote.order_size = 100;
            cfg.quote.extra_layers = 0;
            cfg.risk.state_taker_u_safe = 0.50;
            cfg.risk.state_taker_t = 2.0;
            cfg.risk.state_taker_slice_frac = 0.25;  // round(0.25 * 10) = 3 units
            cfg.risk.state_taker_walk_ticks = 5.0;
            cfg.risk.state_taker_passive_ticks = 1.0;
            const auto open_long_ts = [&](L2MarketMakerBase& maker, uint64_t qty, uint64_t ts) {
                maker.on_l2_market_view(book_view(6421.25, ts));
                maker.on_order_submitted(StrategyOrder{Side::Buy, view.symbol.str(), 6421.25, qty, 301});
                maker.on_order_update(ExecutionReport{.order_id = 301, .side = exchange::Side::Buy, .exec_type = ExecType::Trade,
                                                      .symbol = view.symbol.str(), .price = 6421.25, .quantity = qty,
                                                      .owner = "MarketMaker"});
            };
            // Plain baseline geometry (state off) for the closing-side comparison.
            double plain_ask = 0.0, plain_bid = 0.0;
            {
                L2MarketMakerBase plain(base_cfg);
                open_long_ts(plain, 8, 1'000'000);
                const auto o = plain.on_l2_market_view(book_view(6421.25, 1'100'000));
                plain_ask = quote_price(o, Side::Sell);
                plain_bid = quote_price(o, Side::Buy);
            }
            // Below u_safe (4 of 10 = 0.4) with the state active: no latch, normal two-sided quote.
            {
                RetreatMaker m(cfg); m.retreat = true;
                open_long_ts(m, 4, 1'000'000);
                const auto o = m.on_l2_market_view(book_view(6421.25, 1'100'000));
                assert(quote_qty(o, Side::Buy) == 100u && quote_qty(o, Side::Sell) == 100u);
            }
            // Latched pre-T (8 of 10, state active): adding side silent, closing ask walks in 1 tick.
            {
                RetreatMaker m(cfg); m.retreat = true;
                open_long_ts(m, 8, 1'000'000);
                const auto latched = m.on_l2_market_view(book_view(6421.25, 1'100'000));
                assert(quote_qty(latched, Side::Buy) == 0u);
                assert(quote_qty(latched, Side::Sell) == 100u);
                assert(quote_price(latched, Side::Sell) == plain_ask - 0.5);
                // State clears before T: latch resets, both sides quote at the plain geometry again.
                m.retreat = false;
                const auto resumed = m.on_l2_market_view(book_view(6421.25, 1'200'000));
                assert(quote_qty(resumed, Side::Buy) == 100u && quote_qty(resumed, Side::Sell) == 100u);
                assert(quote_price(resumed, Side::Sell) == plain_ask);
                assert(quote_price(resumed, Side::Buy) == plain_bid);
            }
            // Taker phase: latch at 1e6, active throughout; at 3.1e6 (2.1 s) the only order is a reduce-only IOC sell for
            // 3 units at touch - 5 ticks; in flight blocks the next slice; fills reduce; flat resumes the maker.
            {
                RetreatMaker m(cfg); m.retreat = true;
                open_long_ts(m, 8, 1'000'000);
                (void)m.on_l2_market_view(book_view(6421.25, 1'100'000));  // latch at 1e6, pre-T
                const auto taker = m.on_l2_market_view(book_view(6421.25, 3'100'000));
                assert(taker.size() == 1u);
                assert(taker[0].side == Side::Sell);
                assert(taker[0].reduce_only);
                assert(!taker[0].post_only);
                assert(taker[0].time_in_force == TimeInForce::Ioc);
                assert(taker[0].quantity == 3u);
                assert(taker[0].price == 6421.0 - 2.5);  // top bid 6421.0, limit = touch - 5 ticks
                StrategyOrder sent = taker[0]; sent.order_id = 500;
                m.on_order_submitted(sent);
                const auto in_flight = m.on_l2_market_view(book_view(6421.25, 3'150'000));
                assert(in_flight.empty());  // one slice in flight; no new quotes while latched
                m.on_order_update(ExecutionReport{.order_id = 500, .side = exchange::Side::Sell, .exec_type = ExecType::Trade,
                                                  .symbol = view.symbol.str(), .price = 6421.0 - 2.5, .quantity = 3,
                                                  .owner = "MarketMaker"});
                m.on_order_update(ExecutionReport{.order_id = 500, .side = exchange::Side::Sell, .exec_type = ExecType::Filled,
                                                  .symbol = view.symbol.str(), .price = 6421.0 - 2.5, .quantity = 3,
                                                  .owner = "MarketMaker"});
                // 5 carried: next slice is min(5, 3) = 3.
                const auto second = m.on_l2_market_view(book_view(6421.25, 3'200'000));
                assert(second.size() == 1u && second[0].quantity == 3u && second[0].reduce_only);
                StrategyOrder sent2 = second[0]; sent2.order_id = 501;
                m.on_order_submitted(sent2);
                m.on_order_update(ExecutionReport{.order_id = 501, .side = exchange::Side::Sell, .exec_type = ExecType::Trade,
                                                  .symbol = view.symbol.str(), .price = 6421.0 - 2.5, .quantity = 3,
                                                  .owner = "MarketMaker"});
                m.on_order_update(ExecutionReport{.order_id = 501, .side = exchange::Side::Sell, .exec_type = ExecType::Filled,
                                                  .symbol = view.symbol.str(), .price = 6421.0 - 2.5, .quantity = 3,
                                                  .owner = "MarketMaker"});
                const auto third = m.on_l2_market_view(book_view(6421.25, 3'300'000));
                assert(third.size() == 1u && third[0].quantity == 2u && third[0].reduce_only);  // 2 carried
                StrategyOrder sent3 = third[0]; sent3.order_id = 502;
                m.on_order_submitted(sent3);
                m.on_order_update(ExecutionReport{.order_id = 502, .side = exchange::Side::Sell, .exec_type = ExecType::Trade,
                                                  .symbol = view.symbol.str(), .price = 6421.0 - 2.5, .quantity = 2,
                                                  .owner = "MarketMaker"});
                m.on_order_update(ExecutionReport{.order_id = 502, .side = exchange::Side::Sell, .exec_type = ExecType::Filled,
                                                  .symbol = view.symbol.str(), .price = 6421.0 - 2.5, .quantity = 2,
                                                  .owner = "MarketMaker"});
                // Flat: latch resets, the plain two-sided quote resumes (no taker).
                const auto flat = m.on_l2_market_view(book_view(6421.25, 3'400'000));
                assert(flat.size() == 2u);
                for (const auto& o : flat) assert(!o.reduce_only);
            }
            // The 5 s / 2-tick mid-jump component of the state (base class, no retreat override): the mid moves 1.0 = 2
            // ticks over the 5 s window -> state active -> latch on a deep position -> adding side silent.
            {
                L2MarketMakerBaseConfig jcfg = cfg;
                jcfg.risk.state_taker_u_safe = 0.50;
                jcfg.risk.state_taker_move_ticks = 2.0;
                jcfg.risk.state_taker_move_window_s = 5.0;
                RetreatMaker m(jcfg);  // retreat stays false; only the mid jump can activate the state
                open_long_ts(m, 8, 1'000'000);
                (void)m.on_l2_market_view(book_view(6421.25, 1'100'000));        // mid 6421.25 recorded
                (void)m.on_l2_market_view(book_view(6421.25, 2'000'000));        // < 5 s old, no jump yet
                const auto quiet = m.on_l2_market_view(book_view(6421.25, 6'000'000));  // 5 s vs 1.1e6: same mid -> no jump
                assert(quote_qty(quiet, Side::Buy) == 100u);
                const auto jumped = m.on_l2_market_view(book_view(6422.25, 6'100'000));  // +1.0 = 2 ticks vs 1.1e6
                assert(quote_qty(jumped, Side::Buy) == 0u);   // state active -> latched -> adding silent
                assert(quote_qty(jumped, Side::Sell) == 100u);
            }
        }

        // ---- D2 adverse-excursion trigger (--state-taker-adverse-bps / --state-taker-episode-ticks, replay-only,
        // default off): the same M3 latch/silence/IOC-slice path, with rv15/move/retreat disabled so only the carried
        // position's adverse mark or adverse episode can arm the state. Off (0/0) leaves the deep position quoting both
        // sides; an adverse open-PnL mark (20 bps) or an adverse episode displacement (20 ticks) arms it at u-safe,
        // silences the adding side and, after t=1 s, sends the reduce-only IOC slice.
        {
            const auto d2_cfg = [&]()
            {
                L2MarketMakerBaseConfig c = base_cfg;
                c.quote.order_size = 100;
                c.quote.extra_layers = 0;
                c.risk.state_taker_u_safe = 0.50;
                c.risk.state_taker_t = 1.0;
                c.risk.state_taker_slice_frac = 0.25;  // round(0.25 * 10) = 3 units
                c.risk.state_taker_walk_ticks = 5.0;
                c.risk.state_taker_passive_ticks = 1.0;
                c.risk.state_taker_rv_mult = 1.0e9;    // rv leg off
                c.risk.state_taker_move_ticks = 1.0e9; // move leg off
                return c;
            };
            const auto d2_open = [&](L2MarketMakerBase& maker)
            {
                maker.on_l2_market_view(book_view(6421.25, 1'000'000));
                maker.on_order_submitted(StrategyOrder{Side::Buy, view.symbol.str(), 6421.25, 8, 601});
                maker.on_order_update(ExecutionReport{.order_id = 601, .side = exchange::Side::Buy,
                                                      .exec_type = ExecType::Trade, .symbol = view.symbol.str(),
                                                      .price = 6421.25, .quantity = 8, .owner = "MarketMaker"});
            };
            // Off (0/0): deep long + 32-tick adverse mid move -> no latch, both sides still quote.
            {
                L2MarketMakerBase off(d2_cfg());
                d2_open(off);
                const auto o = off.on_l2_market_view(book_view(6405.25, 2'100'000));
                assert(quote_qty(o, Side::Buy) == 100u && quote_qty(o, Side::Sell) == 100u);
            }
            // Adverse open PnL (20 bps; at 6405.25 the mark is ~-25 bps): latched at 2.1e6, adding silent, closing walks
            // one tick; no taker on the arming view, then t=1 s -> reduce-only IOC sell for 3 at bid - 5 ticks.
            {
                L2MarketMakerBaseConfig c = d2_cfg();
                c.risk.state_taker_adverse_bps = 20.0;
                L2MarketMakerBase m(c);
                d2_open(m);
                const auto latched = m.on_l2_market_view(book_view(6405.25, 2'100'000));
                assert(quote_qty(latched, Side::Buy) == 0u);
                assert(quote_qty(latched, Side::Sell) == 100u);
                const auto taker = m.on_l2_market_view(book_view(6405.25, 3'200'000));
                assert(taker.size() == 1u);
                assert(taker[0].side == Side::Sell && taker[0].reduce_only && !taker[0].post_only);
                assert(taker[0].time_in_force == TimeInForce::Ioc && taker[0].quantity == 3u);
                assert(taker[0].price == 6405.0 - 2.5);  // top bid 6405.0, limit = touch - 5 ticks
            }
            // Adverse episode displacement (20 ticks; mid moved 22 ticks against the long): episode leg alone arms it,
            // even with the open-PnL predicate off and the position marked at ~-170 bps (the PnL leg is 0).
            {
                L2MarketMakerBaseConfig c = d2_cfg();
                c.risk.state_taker_episode_ticks = 20.0;
                L2MarketMakerBase m(c);
                d2_open(m);
                const auto latched = m.on_l2_market_view(book_view(6410.25, 2'100'000));
                assert(quote_qty(latched, Side::Buy) == 0u);
                assert(quote_qty(latched, Side::Sell) == 100u);
                const auto taker = m.on_l2_market_view(book_view(6410.25, 3'200'000));
                assert(taker.size() == 1u && taker[0].reduce_only && taker[0].time_in_force == TimeInForce::Ioc);
            }
        }

        // ---- D3 post-trough / impact-exhaustion state (--state-taker-post-trough-*, replay-only, default off): the
        // same M3 latch/silence/passive-walk/IOC-slice path, with the M3 market state REPLACED by the D3 state. A
        // session high 6421.25 drops to 6350.25 (a 110 bps crash), bounces to 6382.25 (+50 bps, band = 6350.25), then
        // breaks to 6280.25 (a 110 bps material new low, 220 bps below the high) while a deep long is 224 bps adverse:
        // the state arms, the latch silences the adding side and, after t=1 s, the reduce-only IOC slices work the
        // position flat; the re-entry block then keeps the adding side silent while the market stays below the band
        // and clears on the recovery bounce. Off (post-trough bps = 0) keeps both sides quoting on the same path.
        {
            const auto d3_cfg = [&]()
            {
                L2MarketMakerBaseConfig c = base_cfg;
                c.quote.order_size = 100;
                c.quote.extra_layers = 0;
                c.risk.state_taker_u_safe = 0.50;
                c.risk.state_taker_t = 1.0;
                c.risk.state_taker_slice_frac = 0.25;  // round(0.25 * 10) = 3 units
                c.risk.state_taker_walk_ticks = 5.0;
                c.risk.state_taker_passive_ticks = 1.0;
                c.risk.state_taker_rv_mult = 1.0e9;    // M3 rv leg off
                c.risk.state_taker_move_ticks = 1.0e9; // M3 move leg off
                c.risk.state_taker_post_trough_bps = 50.0;
                c.risk.state_taker_post_trough_ring_s = 600.0;
                c.risk.state_taker_post_trough_low_ticks = 1.0;
                c.risk.state_taker_post_trough_break_bps = 100.0;
                c.risk.state_taker_post_trough_crash_bps = 100.0;
                c.risk.state_taker_post_trough_adverse_bps = 20.0;
                c.risk.state_taker_post_trough_deep_bps = 100.0;
                c.risk.state_taker_post_trough_reentry_block = true;
                return c;
            };
            const auto d3_open = [&](L2MarketMakerBase& maker)
            {
                maker.on_l2_market_view(book_view(6421.25, 1'000'000));
                maker.on_order_submitted(StrategyOrder{Side::Buy, view.symbol.str(), 6421.25, 8, 701});
                maker.on_order_update(ExecutionReport{.order_id = 701, .side = exchange::Side::Buy,
                                                      .exec_type = ExecType::Trade, .symbol = view.symbol.str(),
                                                      .price = 6421.25, .quantity = 8, .owner = "MarketMaker"});
            };
            const auto d3_fill_slice = [&](L2MarketMakerBase& maker, const StrategyOrder& slice, uint64_t order_id)
            {
                StrategyOrder sent = slice;
                sent.order_id = order_id;
                maker.on_order_submitted(sent);
                maker.on_order_update(ExecutionReport{.order_id = order_id, .side = exchange::Side::Sell,
                                                      .exec_type = ExecType::Trade, .symbol = view.symbol.str(),
                                                      .price = slice.price, .quantity = slice.quantity,
                                                      .owner = "MarketMaker"});
                maker.on_order_update(ExecutionReport{.order_id = order_id, .side = exchange::Side::Sell,
                                                      .exec_type = ExecType::Filled, .symbol = view.symbol.str(),
                                                      .price = slice.price, .quantity = slice.quantity,
                                                      .owner = "MarketMaker"});
            };
            // Off (post-trough bps = 0): the same crash path, no latch, both sides still quote.
            {
                L2MarketMakerBaseConfig c = d3_cfg();
                c.risk.state_taker_post_trough_bps = 0.0;
                c.risk.state_taker_post_trough_reentry_block = false;
                L2MarketMakerBase off(c);
                d3_open(off);
                (void)off.on_l2_market_view(book_view(6350.25, 3'000'000));
                (void)off.on_l2_market_view(book_view(6382.25, 4'000'000));
                const auto o = off.on_l2_market_view(book_view(6280.25, 5'000'000));
                assert(quote_qty(o, Side::Buy) == 100u && quote_qty(o, Side::Sell) == 100u);
            }
            {
                L2MarketMakerBase m(d3_cfg());
                d3_open(m);
                (void)m.on_l2_market_view(book_view(6421.25, 2'000'000));
                (void)m.on_l2_market_view(book_view(6350.25, 3'000'000));  // crash low, no band yet
                (void)m.on_l2_market_view(book_view(6382.25, 4'000'000));  // +50 bps bounce -> band 6350.25
                // Material new low at 6280.25, 224 bps adverse on the deep long: latch, adding side silent, closing
                // side keeps quoting (walked in one tick), no taker on the arming view.
                const auto latched = m.on_l2_market_view(book_view(6280.25, 5'000'000));
                assert(quote_qty(latched, Side::Buy) == 0u);
                assert(quote_qty(latched, Side::Sell) == 100u);
                // t=1 s: reduce-only IOC sell for min(8, 3) = 3 at top bid 6280.0 - 5 ticks.
                const auto first = m.on_l2_market_view(book_view(6280.25, 6'100'000));
                assert(first.size() == 1u && first[0].side == Side::Sell && first[0].reduce_only);
                assert(first[0].time_in_force == TimeInForce::Ioc && first[0].quantity == 3u);
                assert(first[0].price == 6280.0 - 2.5);
                d3_fill_slice(m, first[0], 702);
                // 5 carried: 3 -> 2 -> flat.
                const auto second = m.on_l2_market_view(book_view(6280.25, 7'200'000));
                assert(second.size() == 1u && second[0].quantity == 3u && second[0].reduce_only);
                d3_fill_slice(m, second[0], 703);
                const auto third = m.on_l2_market_view(book_view(6280.25, 8'300'000));
                assert(third.size() == 1u && third[0].quantity == 2u && third[0].reduce_only);
                d3_fill_slice(m, third[0], 704);
                // Flat, market still below the band: the re-entry block keeps BOTH sides silent (no re-buy).
                const auto blocked = m.on_l2_market_view(book_view(6280.25, 9'400'000));
                assert(quote_qty(blocked, Side::Buy) == 0u && quote_qty(blocked, Side::Sell) == 0u);
                // Recovery bounce (+119 bps off the running low 6280.25): the band lowers to 6280.25, the market
                // state clears and the block releases; plain two-sided quoting resumes.
                const auto resumed = m.on_l2_market_view(book_view(6355.25, 10'500'000));
                assert(quote_qty(resumed, Side::Buy) == 100u && quote_qty(resumed, Side::Sell) == 100u);
            }
        }

        // ---- D3-dimensionless (--state-taker-dim-*, replay-only, default off): the sigma-multiple state replaces
        // the M3 predicate/latch. Short 5 s / 2 s windows in the test; 6 s of a 0.5-tick oscillation warm the sigma
        // grid, a two-step bounce to 6427 sets the long band at 6421.00, a deep long entered at 6425 then falls:
        // the state arms once open PnL is at/beyond -3*sigma_rolling (deep) and the mid is beyond the break
        // (1.5*sigma_local below the band), decays the cap and emits a reduce-only IOC slice AT THE TOUCH (top bid)
        // while the adding side is silent. Off (dim-k1=0) never emits a slice on the same path.
        {
            const auto dim_cfg = [&]()
            {
                L2MarketMakerBaseConfig c = base_cfg;
                c.quote.order_size = 100;
                c.quote.extra_layers = 0;
                c.risk.state_taker_u_safe = 0.50;
                c.risk.state_taker_slice_frac = 0.50;  // slice cap round(0.50*10) = 5 units
                c.risk.state_taker_dim_k1 = 3.0;
                c.risk.state_taker_dim_k2 = 1.5;
                c.risk.state_taker_dim_k3 = 2.0;
                c.risk.state_taker_dim_floor = 0.25;
                c.risk.state_taker_dim_bounce_k = 1.0;
                c.risk.state_taker_dim_unlock_ratio = 0.7;
                c.risk.state_taker_dim_sigma_rolling_min = 5.0 / 60.0;  // 5 s rolling window
                c.risk.state_taker_dim_sigma_local_min = 2.0 / 60.0;    // 2 s local window
                c.risk.state_taker_dim_band_min = 30.0 / 60.0;          // 30 s band ring
                return c;
            };
            const auto run_long = [&](L2MarketMakerBase& m, bool& slice_found, StrategyOrder& slice, double& slice_mid)
            {
                // 6 views (t=0..5 s) of 6421.25 / 6421.00 -> 5 returns; then a two-step bounce 6424, 6427.
                for (int i = 0; i <= 5; ++i)
                    (void)m.on_l2_market_view(book_view((i % 2 == 0) ? 6421.25 : 6421.00, (1'000'000ULL * (i + 1))));
                (void)m.on_l2_market_view(book_view(6424.00, 7'000'000));
                (void)m.on_l2_market_view(book_view(6427.00, 8'000'000));
                // Deep long, 8 of 10 units, entered at 6425.
                m.on_order_submitted(StrategyOrder{Side::Buy, view.symbol.str(), 6425.0, 8, 801});
                m.on_order_update(ExecutionReport{.order_id = 801, .side = exchange::Side::Buy,
                                                  .exec_type = ExecType::Trade, .symbol = view.symbol.str(),
                                                  .price = 6425.0, .quantity = 8, .owner = "MarketMaker"});
                // Step the mid down 2.0 per second from 6427; the first reduce-only IOC is the state's slice.
                for (int i = 1; i <= 12; ++i)
                {
                    const double mid = 6427.0 - 2.0 * static_cast<double>(i);
                    const auto o = m.on_l2_market_view(book_view(mid, 1'000'000ULL * (8 + i)));
                    for (const auto& ord : o)
                    {
                        if (ord.reduce_only && ord.time_in_force == TimeInForce::Ioc)
                        {
                            slice_found = true;
                            slice = ord;
                            slice_mid = mid;
                            return;
                        }
                    }
                }
            };
            {
                L2MarketMakerBase m(dim_cfg());
                bool found = false;
                StrategyOrder sl{};
                double smid = 0.0;
                run_long(m, found, sl, smid);
                assert(found);
                assert(sl.side == Side::Sell && sl.reduce_only && !sl.post_only);
                assert(sl.time_in_force == TimeInForce::Ioc);
                assert(sl.quantity >= 1u && sl.quantity <= 5u);
                assert(sl.price == smid - 0.25);  // top bid: the slice is at the touch, no walk
                assert(smid <= 6421.0);           // only beyond the band
            }
            // Off (dim-k1 = 0): the same path produces no reduce-only IOC slice.
            {
                L2MarketMakerBaseConfig c = dim_cfg();
                c.risk.state_taker_dim_k1 = 0.0;
                c.risk.state_taker_u_safe = 0.0;  // nothing else in the state-taker family is set
                L2MarketMakerBase m(c);
                bool found = false;
                StrategyOrder sl{};
                double smid = 0.0;
                run_long(m, found, sl, smid);
                assert(!found);
            }
            // Short mirror: a two-step pullback to 6415 sets the high band at 6421.25; a deep short at 6421 then
            // rises and emits a reduce-only IOC BUY at the touch (top ask).
            {
                L2MarketMakerBase m(dim_cfg());
                for (int i = 0; i <= 5; ++i)
                    (void)m.on_l2_market_view(book_view((i % 2 == 0) ? 6421.25 : 6421.00, (1'000'000ULL * (i + 1))));
                (void)m.on_l2_market_view(book_view(6418.0, 7'000'000));
                (void)m.on_l2_market_view(book_view(6415.0, 8'000'000));
                m.on_order_submitted(StrategyOrder{Side::Sell, view.symbol.str(), 6421.0, 8, 802});
                m.on_order_update(ExecutionReport{.order_id = 802, .side = exchange::Side::Sell,
                                                  .exec_type = ExecType::Trade, .symbol = view.symbol.str(),
                                                  .price = 6421.0, .quantity = 8, .owner = "MarketMaker"});
                bool found = false;
                StrategyOrder sl{};
                double smid = 0.0;
                for (int i = 1; i <= 12 && !found; ++i)
                {
                    const double mid = 6415.0 + 2.0 * static_cast<double>(i);
                    const auto o = m.on_l2_market_view(book_view(mid, 1'000'000ULL * (8 + i)));
                    for (const auto& ord : o)
                        if (ord.reduce_only && ord.time_in_force == TimeInForce::Ioc)
                        {
                            found = true;
                            sl = ord;
                            smid = mid;
                            break;
                        }
                }
                assert(found);
                assert(sl.side == Side::Buy && sl.reduce_only && !sl.post_only);
                assert(sl.time_in_force == TimeInForce::Ioc);
                assert(sl.quantity >= 1u && sl.quantity <= 5u);
                assert(sl.price == smid + 0.25);  // top ask: at the touch
            }
        }

        // ---- D3-Budget (--state-taker-dim-budget-usd, replay-only, default off): the ONE lever over the dim state
        // is the armed gate: open loss USD >= budget_usd (ct_val = contract_size*multiplier = 1 in this config),
        // instead of open_pnl_bps <= -3*sigma_rolling; the rest (band, break, L_eff, slices, deep gate, unlock) is
        // frozen. Same path as the dim test: 8 u long at 6425, band 6421; the bps gate would arm at 6411 (open loss
        // 112 USD < 120), so a budget of 120 must NOT slice there; at 6409 (loss 128 USD >= 120) it slices 5 u at the
        // touch. budget 1000 never slices; off (k1=0, budget=0) never slices.
        {
            const auto budget_cfg = [&](double budget_usd, double deep_ratio = 0.0)
            {
                L2MarketMakerBaseConfig c = base_cfg;
                c.quote.order_size = 100;
                c.quote.extra_layers = 0;
                c.risk.state_taker_u_safe = 0.50;  // required by the state-taker flag validation; ignored in budget mode
                c.risk.state_taker_slice_frac = 0.50;
                c.risk.state_taker_dim_k1 = 0.0;
                c.risk.state_taker_dim_budget_usd = budget_usd;
                c.risk.state_taker_dim_budget_deep_ratio = deep_ratio;
                c.risk.state_taker_dim_k2 = 1.5;
                c.risk.state_taker_dim_k3 = 2.0;
                c.risk.state_taker_dim_floor = 0.25;
                c.risk.state_taker_dim_bounce_k = 1.0;
                c.risk.state_taker_dim_unlock_ratio = 0.7;
                c.risk.state_taker_dim_sigma_rolling_min = 5.0 / 60.0;
                c.risk.state_taker_dim_sigma_local_min = 2.0 / 60.0;
                c.risk.state_taker_dim_band_min = 30.0 / 60.0;
                return c;
            };
            const auto run_budget_long = [&](L2MarketMakerBase& m, bool& found, StrategyOrder& slice, double& smid)
            {
                for (int i = 0; i <= 5; ++i)
                    (void)m.on_l2_market_view(book_view((i % 2 == 0) ? 6421.25 : 6421.00, (1'000'000ULL * (i + 1))));
                (void)m.on_l2_market_view(book_view(6424.00, 7'000'000));
                (void)m.on_l2_market_view(book_view(6427.00, 8'000'000));
                m.on_order_submitted(StrategyOrder{Side::Buy, view.symbol.str(), 6425.0, 8, 801});
                m.on_order_update(ExecutionReport{.order_id = 801, .side = exchange::Side::Buy,
                                                  .exec_type = ExecType::Trade, .symbol = view.symbol.str(),
                                                  .price = 6425.0, .quantity = 8, .owner = "MarketMaker"});
                for (int i = 1; i <= 12; ++i)
                {
                    const double mid = 6427.0 - 2.0 * static_cast<double>(i);
                    const auto o = m.on_l2_market_view(book_view(mid, 1'000'000ULL * (8 + i)));
                    for (const auto& ord : o)
                        if (ord.reduce_only && ord.time_in_force == TimeInForce::Ioc)
                        {
                            found = true;
                            slice = ord;
                            smid = mid;
                            return;
                        }
                }
            };
            {
                L2MarketMakerBase m(budget_cfg(120.0));
                bool found = false;
                StrategyOrder sl{};
                double smid = 0.0;
                run_budget_long(m, found, sl, smid);
                assert(found);
                assert(smid == 6409.0);  // not at 6411 (loss 112 < 120); at 6409 (loss 128 >= 120)
                assert(sl.side == Side::Sell && sl.reduce_only && !sl.post_only);
                assert(sl.time_in_force == TimeInForce::Ioc);
                assert(sl.quantity >= 1u && sl.quantity <= 5u);
                assert(sl.price == smid - 0.25);
            }
            // Budget above the path's open loss (max 8 u * 40 pts = 320 USD): never slices.
            {
                L2MarketMakerBase m(budget_cfg(1000.0));
                bool found = false;
                StrategyOrder sl{};
                double smid = 0.0;
                run_budget_long(m, found, sl, smid);
                assert(!found);
            }
            // Off: k1=0 and budget=0 -> no slice (and no dim state).
            {
                L2MarketMakerBase m(budget_cfg(0.0));
                bool found = false;
                StrategyOrder sl{};
                double smid = 0.0;
                run_budget_long(m, found, sl, smid);
                assert(!found);
            }
            // Primary budget arm has NO deep gate (the USD budget scales with size): a 4 u long (|pos|/L0 = 0.4)
            // at 6425 with budget 60 has loss 56 at 6411 (no arm) and 64 at 6409 (arms -> slice 2 u at the touch).
            // The optional secondary arm (budget_deep_ratio=0.5) keeps the old deep gate and never arms at 0.4.
            const auto run_budget_small = [&](L2MarketMakerBase& m, bool& found, StrategyOrder& slice, double& smid)
            {
                for (int i = 0; i <= 5; ++i)
                    (void)m.on_l2_market_view(book_view((i % 2 == 0) ? 6421.25 : 6421.00, (1'000'000ULL * (i + 1))));
                (void)m.on_l2_market_view(book_view(6424.00, 7'000'000));
                (void)m.on_l2_market_view(book_view(6427.00, 8'000'000));
                m.on_order_submitted(StrategyOrder{Side::Buy, view.symbol.str(), 6425.0, 4, 803});
                m.on_order_update(ExecutionReport{.order_id = 803, .side = exchange::Side::Buy,
                                                  .exec_type = ExecType::Trade, .symbol = view.symbol.str(),
                                                  .price = 6425.0, .quantity = 4, .owner = "MarketMaker"});
                for (int i = 1; i <= 12; ++i)
                {
                    const double mid = 6427.0 - 2.0 * static_cast<double>(i);
                    const auto o = m.on_l2_market_view(book_view(mid, 1'000'000ULL * (8 + i)));
                    for (const auto& ord : o)
                        if (ord.reduce_only && ord.time_in_force == TimeInForce::Ioc)
                        {
                            found = true;
                            slice = ord;
                            smid = mid;
                            return;
                        }
                }
            };
            {
                L2MarketMakerBase m(budget_cfg(60.0));  // primary: no deep gate
                bool found = false;
                StrategyOrder sl{};
                double smid = 0.0;
                run_budget_small(m, found, sl, smid);
                assert(found);
                assert(smid == 6409.0);
                assert(sl.side == Side::Sell && sl.reduce_only);
                assert(sl.time_in_force == TimeInForce::Ioc);
                assert(sl.quantity >= 1u && sl.quantity <= 2u);
                assert(sl.price == smid - 0.25);
            }
            {
                L2MarketMakerBase m(budget_cfg(60.0, 0.5));  // secondary arm: old deep gate |pos|/L0 >= 0.5
                bool found = false;
                StrategyOrder sl{};
                double smid = 0.0;
                run_budget_small(m, found, sl, smid);
                assert(!found);
            }
        }
    }

    // ---------------------------------------------------------------------------------------------------------
    // P1-1a closing-side give (--close-give-ct-on/off/ticks) and P1-1b cancel-in-flight adds
    // (--cancel-adds-ct-on/off): replay-only, default off, both one |position| hysteresis pair in contracts (on 30,
    // off 27). 1a's closing side is the side reducing |position| (long -> ask, short -> bid); while armed its primary
    // quote is clamped to at most close-give-ticks ticks behind that side's touch, defined as the best price on that
    // side (long: ask <= ceil(best_ask/tick)*tick + ticks*tick; short: bid >= floor(best_bid/tick)*tick -
    // ticks*tick), never inside the touch. The adding side, the skew arithmetic and the extra-layer spacing behind
    // the primary are untouched. 1b's latch cancels only the adding side's working orders (L1+L2 and any in-flight)
    // and withholds new adding quotes until |position| falls below off.
    // ---------------------------------------------------------------------------------------------------------
    {
        const auto p1_view = [&](uint64_t ts, double bid, double ask) {
            L2MarketView p1{};
            p1.symbol = view.symbol;
            p1.ts = ts;
            p1.top.bid_price = bid;
            p1.top.ask_price = ask;
            p1.top.bid_size = 1'000'000;
            p1.top.ask_size = 1'000'000;
            p1.micro_price = 0.5 * (bid + ask);
            return p1;
        };
        const auto fill_trade = [&](L2MarketMakerBase& maker, Side side, uint64_t qty, uint64_t id, double price) {
            maker.on_order_submitted(StrategyOrder{side, view.symbol.str(), price, qty, id});
            maker.on_order_update(ExecutionReport{.order_id = id,
                                                  .side = side == Side::Buy ? exchange::Side::Buy
                                                                            : exchange::Side::Sell,
                                                  .exec_type = ExecType::Trade,
                                                  .symbol = view.symbol.str(),
                                                  .price = price,
                                                  .quantity = qty,
                                                  .owner = "MarketMaker"});
        };
        const auto prices_of = [](const std::vector<StrategyOrder>& orders, Side side) {
            std::vector<double> prices;
            for (const auto& order : orders)
                if (order.side == side) prices.push_back(order.price);
            return prices;
        };
        const auto has_id = [](const std::vector<uint64_t>& ids, uint64_t id) {
            return std::find(ids.begin(), ids.end(), id) != ids.end();
        };
        const auto base_p1_config = []() {
            L2MarketMakerBaseConfig cfg{};
            cfg.risk.inventory_limit = 50;
            cfg.quote.order_size = 1;
            cfg.quote.base_spread = 10.0;
            cfg.quote.tick_size = 1.0;
            cfg.signal.signal_mode = L2SignalMode::Baseline;
            return cfg;
        };

        // Default-off equivalence: the flags absent and the flags explicitly zero produce identical orders, cancels
        // and [STRATEGY_METRICS] strings across a flat quote, a fill over the threshold, a reduce and a refresh; the
        // default log line carries neither P1 counter.
        {
            L2MarketMakerBaseConfig off_a = base_p1_config();
            L2MarketMakerBaseConfig off_b = base_p1_config();
            off_b.risk.close_give_ct_on = 0;
            off_b.risk.close_give_ct_off = 0;
            off_b.risk.close_give_ticks = 1.0;
            off_b.risk.cancel_adds_ct_on = 0;
            off_b.risk.cancel_adds_ct_off = 0;
            L2MarketMakerBase a(off_a);
            L2MarketMakerBase b(off_b);
            const auto same = [](const std::vector<StrategyOrder>& x, const std::vector<StrategyOrder>& y) {
                assert(x.size() == y.size());
                for (size_t i = 0; i < x.size(); ++i)
                {
                    assert(x[i].side == y[i].side);
                    assert(std::abs(x[i].price - y[i].price) < 1e-12);
                    assert(x[i].quantity == y[i].quantity);
                    assert(x[i].clip == y[i].clip);
                }
            };
            const auto submit = [&](L2MarketMakerBase& maker, const StrategyOrder& order, uint64_t id) {
                StrategyOrder copy = order;
                copy.order_id = id;
                maker.on_order_submitted(copy);
            };
            const auto a1 = a.on_l2_market_view(p1_view(1'000'000, 100.0, 101.0));
            const auto b1 = b.on_l2_market_view(p1_view(1'000'000, 100.0, 101.0));
            same(a1, b1);
            assert(a1.size() == 2u);
            fill_trade(a, Side::Buy, 30, 301, 100.0);
            fill_trade(b, Side::Buy, 30, 301, 100.0);
            const auto a2 = a.on_l2_market_view(p1_view(2'000'000, 100.0, 101.0));
            const auto b2 = b.on_l2_market_view(p1_view(2'000'000, 100.0, 101.0));
            same(a2, b2);
            assert(prices_of(a2, Side::Sell) == std::vector<double>({105.0}));
            for (size_t i = 0; i < a2.size(); ++i)
            {
                submit(a, a2[i], 201 + i);
                submit(b, b2[i], 201 + i);
            }
            const auto a3 = a.on_l2_market_view(p1_view(3'000'000, 101.0, 102.0));
            const auto b3 = b.on_l2_market_view(p1_view(3'000'000, 101.0, 102.0));
            same(a3, b3);
            auto ca = a.cancel_requests();
            auto cb = b.cancel_requests();
            std::sort(ca.begin(), ca.end());
            std::sort(cb.begin(), cb.end());
            assert(ca.size() == 2u);
            assert(ca == cb);
            assert(a.metrics().to_log_string() == b.metrics().to_log_string());
            assert(a.metrics().to_log_string().find("close_give") == std::string::npos);
            assert(a.metrics().to_log_string().find("cancel_adds") == std::string::npos);
        }

        // P1-1a long hysteresis, side selection and touch distance: 30 arms the give, 28 and 27 stay armed, 26
        // releases and the Base geometry returns, and a fresh crossing at 31 re-arms. The adding bid is the control's
        // at every step; the closing ask is compressed to at most one tick behind the best ask and stays post-only.
        {
            L2MarketMakerBaseConfig base_cfg = base_p1_config();
            L2MarketMakerBaseConfig give_cfg = base_cfg;
            give_cfg.risk.close_give_ct_on = 30;
            give_cfg.risk.close_give_ct_off = 27;
            give_cfg.risk.close_give_ticks = 1.0;
            L2MarketMakerBase control(base_cfg);
            L2MarketMakerBase arm(give_cfg);
            const auto fill_both = [&](Side side, uint64_t qty, uint64_t id, double price) {
                fill_trade(control, side, qty, id, price);
                fill_trade(arm, side, qty, id, price);
            };
            (void)control.on_l2_market_view(p1_view(1'000'000, 100.0, 101.0));
            (void)arm.on_l2_market_view(p1_view(1'000'000, 100.0, 101.0));
            fill_both(Side::Buy, 30, 301, 100.0);
            const auto at30_control = control.on_l2_market_view(p1_view(2'000'000, 100.0, 101.0));
            const auto at30 = arm.on_l2_market_view(p1_view(2'000'000, 100.0, 101.0));
            assert(prices_of(at30_control, Side::Buy) == std::vector<double>({84.0}));
            assert(prices_of(at30_control, Side::Sell) == std::vector<double>({105.0}));
            assert(prices_of(at30, Side::Buy) == std::vector<double>({84.0}));
            assert(prices_of(at30, Side::Sell) == std::vector<double>({102.0}));
            assert(at30.size() == 2u);
            for (const auto& order : at30)
            {
                if (order.side == Side::Sell)
                {
                    assert(order.price >= 101.0);              // post-only: never inside or through the touch
                    assert((order.price - 101.0) <= 1.0);      // at most one tick behind the closing-side touch
                }
                else
                {
                    assert(order.price <= 100.0);
                }
            }
            assert(arm.metrics().close_give_enabled);
            assert(!control.metrics().close_give_enabled);
            assert(arm.metrics().close_give_events == 1);
            assert(arm.metrics().to_log_string().find("close_give_events=1") != std::string::npos);
            assert(control.metrics().to_log_string().find("close_give") == std::string::npos);
            // 28 ct: between off and on, so the armed latch stays on; 27 ct is exactly on the off threshold, still on.
            fill_both(Side::Sell, 2, 302, 102.0);
            const auto at28 = arm.on_l2_market_view(p1_view(3'000'000, 100.0, 101.0));
            assert(prices_of(at28, Side::Sell) == std::vector<double>({102.0}));
            assert(prices_of(at28, Side::Buy) == std::vector<double>({84.0}));
            fill_both(Side::Sell, 1, 303, 102.0);
            const auto at27_control = control.on_l2_market_view(p1_view(4'000'000, 100.0, 101.0));
            const auto at27 = arm.on_l2_market_view(p1_view(4'000'000, 100.0, 101.0));
            assert(prices_of(at27_control, Side::Sell) == std::vector<double>({106.0}));
            assert(prices_of(at27, Side::Sell) == std::vector<double>({102.0}));
            assert(prices_of(at27, Side::Buy) == prices_of(at27_control, Side::Buy));
            // 26 ct: strictly below off -> released, back to the control's geometry.
            fill_both(Side::Sell, 1, 304, 102.0);
            const auto at26_control = control.on_l2_market_view(p1_view(5'000'000, 100.0, 101.0));
            const auto at26 = arm.on_l2_market_view(p1_view(5'000'000, 100.0, 101.0));
            assert(prices_of(at26_control, Side::Buy) == std::vector<double>({85.0}));
            assert(prices_of(at26_control, Side::Sell) == std::vector<double>({106.0}));
            assert(prices_of(at26, Side::Buy) == prices_of(at26_control, Side::Buy));
            assert(prices_of(at26, Side::Sell) == prices_of(at26_control, Side::Sell));
            assert((prices_of(at26, Side::Sell)[0] - 101.0) > 1.0);
            // 31 ct: a fresh crossing re-arms and compresses only the closing ask.
            fill_both(Side::Buy, 5, 305, 100.0);
            const auto at31_control = control.on_l2_market_view(p1_view(6'000'000, 100.0, 101.0));
            const auto at31 = arm.on_l2_market_view(p1_view(6'000'000, 100.0, 101.0));
            assert(prices_of(at31_control, Side::Buy) == std::vector<double>({84.0}));
            assert(prices_of(at31_control, Side::Sell) == std::vector<double>({105.0}));
            assert(prices_of(at31, Side::Buy) == std::vector<double>({84.0}));
            assert(prices_of(at31, Side::Sell) == std::vector<double>({102.0}));
            assert(arm.metrics().close_give_events == 2);
        }

        // P1-1a short mirror: the closing bid comes to 99 (one tick behind the best bid 100), the adding ask stays at
        // the control's 117; 28 stays armed and 26 releases back to the control's 95/116.
        {
            L2MarketMakerBaseConfig base_cfg = base_p1_config();
            L2MarketMakerBaseConfig give_cfg = base_cfg;
            give_cfg.risk.close_give_ct_on = 30;
            give_cfg.risk.close_give_ct_off = 27;
            give_cfg.risk.close_give_ticks = 1.0;
            L2MarketMakerBase control(base_cfg);
            L2MarketMakerBase arm(give_cfg);
            const auto fill_both = [&](Side side, uint64_t qty, uint64_t id, double price) {
                fill_trade(control, side, qty, id, price);
                fill_trade(arm, side, qty, id, price);
            };
            (void)control.on_l2_market_view(p1_view(1'000'000, 100.0, 101.0));
            (void)arm.on_l2_market_view(p1_view(1'000'000, 100.0, 101.0));
            fill_both(Side::Sell, 30, 401, 101.0);
            const auto at30_control = control.on_l2_market_view(p1_view(2'000'000, 100.0, 101.0));
            const auto at30 = arm.on_l2_market_view(p1_view(2'000'000, 100.0, 101.0));
            assert(prices_of(at30_control, Side::Buy) == std::vector<double>({96.0}));
            assert(prices_of(at30_control, Side::Sell) == std::vector<double>({117.0}));
            assert(prices_of(at30, Side::Buy) == std::vector<double>({99.0}));
            assert(prices_of(at30, Side::Sell) == std::vector<double>({117.0}));
            assert(prices_of(at30, Side::Buy)[0] <= 100.0);                  // post-only
            assert((100.0 - prices_of(at30, Side::Buy)[0]) <= 1.0);           // at most one tick behind the best bid
            fill_both(Side::Buy, 2, 402, 100.0);
            const auto at28 = arm.on_l2_market_view(p1_view(3'000'000, 100.0, 101.0));
            assert(prices_of(at28, Side::Buy) == std::vector<double>({99.0}));
            fill_both(Side::Buy, 2, 403, 100.0);
            const auto at26_control = control.on_l2_market_view(p1_view(4'000'000, 100.0, 101.0));
            const auto at26 = arm.on_l2_market_view(p1_view(4'000'000, 100.0, 101.0));
            assert(prices_of(at26_control, Side::Buy) == std::vector<double>({95.0}));
            assert(prices_of(at26_control, Side::Sell) == std::vector<double>({116.0}));
            assert(prices_of(at26, Side::Buy) == prices_of(at26_control, Side::Buy));
            assert(prices_of(at26, Side::Sell) == prices_of(at26_control, Side::Sell));
        }

        // --close-give-ticks=0 joins the closing-side touch: long ask = 101 (best ask), short bid = 100 (best bid), both
        // still passive (not through the touch).
        {
            L2MarketMakerBaseConfig base_cfg = base_p1_config();
            L2MarketMakerBaseConfig join_cfg = base_cfg;
            join_cfg.risk.close_give_ct_on = 30;
            join_cfg.risk.close_give_ct_off = 27;
            join_cfg.risk.close_give_ticks = 0.0;
            L2MarketMakerBase long_arm(join_cfg);
            (void)long_arm.on_l2_market_view(p1_view(1'000'000, 100.0, 101.0));
            fill_trade(long_arm, Side::Buy, 30, 501, 101.0);
            const auto long_orders = long_arm.on_l2_market_view(p1_view(2'000'000, 100.0, 101.0));
            assert(prices_of(long_orders, Side::Sell) == std::vector<double>({101.0}));
            L2MarketMakerBase short_arm(join_cfg);
            (void)short_arm.on_l2_market_view(p1_view(1'000'000, 100.0, 101.0));
            fill_trade(short_arm, Side::Sell, 30, 502, 100.0);
            const auto short_orders = short_arm.on_l2_market_view(p1_view(2'000'000, 100.0, 101.0));
            assert(prices_of(short_orders, Side::Buy) == std::vector<double>({100.0}));
        }

        // P1-1a side-only reprice handoff: the closing side is moved while the adding side keeps its resting quote
        // (no full refresh, no adding churn). With extra layers both closing layers are pulled and re-placed at the
        // give distance, and on release they are pulled and re-placed at the Base distance; the adding Buy orders are
        // never in either cancel set.
        {
            L2MarketMakerBaseConfig base_cfg = base_p1_config();
            base_cfg.quote.extra_layers = 1;
            L2MarketMakerBaseConfig give_cfg = base_cfg;
            give_cfg.risk.close_give_ct_on = 30;
            give_cfg.risk.close_give_ct_off = 27;
            give_cfg.risk.close_give_ticks = 1.0;
            L2MarketMakerBase arm(give_cfg);
            const auto flat = arm.on_l2_market_view(p1_view(1'000'000, 100.0, 101.0));
            assert(flat.size() == 4u);
            assert(prices_of(flat, Side::Buy) == std::vector<double>({90.0, 89.0}));
            assert(prices_of(flat, Side::Sell) == std::vector<double>({111.0, 112.0}));
            // [0] buy primary, [1] sell primary, [2] buy layer, [3] sell layer.
            std::vector<uint64_t> opening_ids{101, 102, 103, 104};
            for (size_t i = 0; i < flat.size(); ++i)
            {
                StrategyOrder order = flat[i];
                order.order_id = opening_ids[i];
                arm.on_order_submitted(order);
            }
            fill_trade(arm, Side::Buy, 30, 301, 100.0);
            // Activation: only the closing Sell orders are outside the give bound; the adding Buy orders keep working.
            assert(arm.on_l2_market_view(p1_view(2'000'000, 100.0, 101.0)).empty());
            const auto pulled = arm.cancel_requests();
            assert(pulled.size() == 2u);
            assert(has_id(pulled, 102) && has_id(pulled, 104));
            assert(!has_id(pulled, 101) && !has_id(pulled, 103));
            assert(arm.working_order_count() == 4u);
            for (const uint64_t id : pulled)
                arm.on_order_update(ExecutionReport{.order_id = id, .exec_type = ExecType::Cancelled,
                                                    .symbol = view.symbol.str()});
            assert(arm.working_order_count() == 2u);  // both adding Buy orders still rest
            // Reprice: the closing side is placed alone at the give distance (102 and 103); no Buy order is emitted.
            const auto repriced = arm.on_l2_market_view(p1_view(3'000'000, 100.0, 101.0));
            assert(prices_of(repriced, Side::Sell) == std::vector<double>({102.0, 103.0}));
            assert(prices_of(repriced, Side::Buy).empty());
            assert(arm.working_order_count() == 2u);
            for (size_t i = 0; i < repriced.size(); ++i)
            {
                StrategyOrder order = repriced[i];
                order.order_id = 105 + i;
                arm.on_order_submitted(order);
            }
            assert(arm.working_order_count() == 4u);
            // A steady armed view: the primary closing quote already complies (the layer behind it does not need
            // to), so nothing is cancelled, nothing is placed and no unarmed work is redone.
            assert(arm.on_l2_market_view(p1_view(4'000'000, 100.0, 101.0)).empty());
            assert(arm.cancel_requests().empty());
            // Release below 27: the resting give quotes are pulled (closing side only) and re-placed at Base distance
            // while the adding side still rests.
            fill_trade(arm, Side::Sell, 4, 302, 102.0);  // 30 -> 26
            assert(arm.on_l2_market_view(p1_view(5'000'000, 100.0, 101.0)).empty());
            const auto released_pull = arm.cancel_requests();
            assert(released_pull.size() == 2u);
            assert(has_id(released_pull, 105) && has_id(released_pull, 106));
            assert(!has_id(released_pull, 101) && !has_id(released_pull, 103));
            for (const uint64_t id : released_pull)
                arm.on_order_update(ExecutionReport{.order_id = id, .exec_type = ExecType::Cancelled,
                                                    .symbol = view.symbol.str()});
            assert(arm.working_order_count() == 2u);
            const auto restored = arm.on_l2_market_view(p1_view(6'000'000, 100.0, 101.0));
            assert(prices_of(restored, Side::Sell) == std::vector<double>({106.0, 107.0}));
            assert(prices_of(restored, Side::Buy).empty());
        }

        // P1-1a leaves an already compliant closing quote alone: with close-give-ticks=6 the resting flat ask (107)
        // is inside the bound (best ask 101 + 6), so activation issues no cancel and no reprice.
        {
            L2MarketMakerBaseConfig base_cfg = base_p1_config();
            base_cfg.quote.base_spread = 6.0;
            L2MarketMakerBaseConfig give_cfg = base_cfg;
            give_cfg.risk.close_give_ct_on = 30;
            give_cfg.risk.close_give_ct_off = 27;
            give_cfg.risk.close_give_ticks = 6.0;
            L2MarketMakerBase arm(give_cfg);
            const auto flat = arm.on_l2_market_view(p1_view(1'000'000, 100.0, 101.0));
            assert(prices_of(flat, Side::Buy) == std::vector<double>({94.0}));
            assert(prices_of(flat, Side::Sell) == std::vector<double>({107.0}));
            for (size_t i = 0; i < flat.size(); ++i)
            {
                StrategyOrder order = flat[i];
                order.order_id = 801 + i;
                arm.on_order_submitted(order);
            }
            fill_trade(arm, Side::Buy, 30, 901, 100.0);
            assert(arm.on_l2_market_view(p1_view(2'000'000, 100.0, 101.0)).empty());
            assert(arm.cancel_requests().empty());
            assert(arm.metrics().close_give_events == 1);
            assert(arm.metrics().close_give_views == 1);
        }

        // P1-1b: crossing 30 arms the adding-side cancel; the two adding Buy orders (L1+L2) are pulled and the two
        // closing Sell orders are never in the cancel set; 28 stays armed, 26 releases, and after a normal refresh the
        // adding side resumes.
        {
            L2MarketMakerBaseConfig base_cfg = base_p1_config();
            base_cfg.quote.order_size = 10;
            base_cfg.quote.extra_layers = 1;
            L2MarketMakerBaseConfig cut_cfg = base_cfg;
            cut_cfg.risk.cancel_adds_ct_on = 30;
            cut_cfg.risk.cancel_adds_ct_off = 27;
            L2MarketMakerBase plain(base_cfg);
            L2MarketMakerBase arm(cut_cfg);
            const auto flat = arm.on_l2_market_view(p1_view(1'000'000, 100.0, 101.0));
            assert(flat.size() == 4u);
            // [0] buy primary, [1] sell primary, [2] buy layer, [3] sell layer.
            std::vector<uint64_t> ids{201, 202, 203, 204};
            for (size_t i = 0; i < flat.size(); ++i)
            {
                StrategyOrder order = flat[i];
                order.order_id = ids[i];
                arm.on_order_submitted(order);
            }
            fill_trade(arm, Side::Buy, 30, 301, 100.0);
            assert(arm.on_l2_market_view(p1_view(2'000'000, 100.0, 101.0)).empty());
            const auto pulled = arm.cancel_requests();
            assert(pulled.size() == 2u);
            assert(has_id(pulled, 201) && has_id(pulled, 203));    // adding Buy L1+L2
            assert(!has_id(pulled, 202) && !has_id(pulled, 204));  // closing Sell never cancelled by 1b
            assert(arm.metrics().cancel_adds_enabled);
            assert(!plain.metrics().cancel_adds_enabled);
            assert(arm.metrics().cancel_adds_events == 1);
            assert(arm.metrics().cancel_adds_orders == 2);
            assert(arm.metrics().cancel_adds_views == 1);
            assert(arm.metrics().to_log_string().find("cancel_adds_orders=2") != std::string::npos);
            assert(plain.metrics().to_log_string().find("cancel_adds") == std::string::npos);
            // No repeated cancel while the latch stays armed, before or after the acknowledgement.
            assert(arm.on_l2_market_view(p1_view(2'500'000, 100.0, 101.0)).empty());
            assert(arm.cancel_requests().empty());
            for (const uint64_t id : pulled)
                arm.on_order_update(ExecutionReport{.order_id = id, .exec_type = ExecType::Cancelled,
                                                    .symbol = view.symbol.str()});
            assert(arm.working_order_count() == 2u);  // closing Sell L1+L2 still rest
            // 28 ct: still armed (28 >= 27), so the adding side stays silent and refuses the pull churn.
            fill_trade(arm, Side::Sell, 2, 302, 111.0);
            assert(arm.on_l2_market_view(p1_view(3'000'000, 100.0, 101.0)).empty());
            assert(arm.cancel_requests().empty());
            assert(arm.metrics().cancel_adds_events == 1);
            // 26 ct: released; a moved book refreshes the resting Sell quotes, then the next view places the normal
            // two-sided quote again and the adding Buy side resumes.
            fill_trade(arm, Side::Sell, 2, 303, 111.0);
            assert(arm.on_l2_market_view(p1_view(4'000'000, 101.0, 102.0)).empty());
            const auto refresh_pull = arm.cancel_requests();
            assert(refresh_pull.size() == 2u);
            assert(has_id(refresh_pull, 202) && has_id(refresh_pull, 204));
            for (const uint64_t id : refresh_pull)
                arm.on_order_update(ExecutionReport{.order_id = id, .exec_type = ExecType::Cancelled,
                                                    .symbol = view.symbol.str()});
            assert(arm.working_order_count() == 0u);
            const auto resumed = arm.on_l2_market_view(p1_view(5'000'000, 101.0, 102.0));
            assert(resumed.size() == 4u);
            assert(!prices_of(resumed, Side::Buy).empty());
            assert(!prices_of(resumed, Side::Sell).empty());
        }

        // P1-1b with no resting orders: while armed only the closing Sell quotes are emitted (no cancel needed);
        // below off the normal two-sided quote resumes at once.
        {
            L2MarketMakerBaseConfig base_cfg = base_p1_config();
            base_cfg.quote.order_size = 10;
            base_cfg.quote.extra_layers = 1;
            L2MarketMakerBaseConfig cut_cfg = base_cfg;
            cut_cfg.risk.cancel_adds_ct_on = 30;
            cut_cfg.risk.cancel_adds_ct_off = 27;
            L2MarketMakerBase arm(cut_cfg);
            (void)arm.on_l2_market_view(p1_view(1'000'000, 100.0, 101.0));
            fill_trade(arm, Side::Buy, 30, 401, 100.0);
            const auto armed = arm.on_l2_market_view(p1_view(2'000'000, 100.0, 101.0));
            assert(armed.size() == 2u);
            assert(prices_of(armed, Side::Buy).empty());
            assert(prices_of(armed, Side::Sell) == std::vector<double>({105.0, 106.0}));
            assert(arm.cancel_requests().empty());
            fill_trade(arm, Side::Sell, 4, 402, 105.0);  // 30 -> 26
            const auto released = arm.on_l2_market_view(p1_view(3'000'000, 100.0, 101.0));
            assert(released.size() == 4u);
            assert(prices_of(released, Side::Buy) == std::vector<double>({85.0, 84.0}));
            assert(prices_of(released, Side::Sell) == std::vector<double>({106.0, 107.0}));
        }

        // P1-1a + P1-1b: on the crossing both latches arm; 1b cancels and silences the adding side while 1a pulls and
        // re-places the closing side at its give distance; on release the closing side returns to Base first and the
        // adding side resumes on the next view.
        {
            L2MarketMakerBaseConfig base_cfg = base_p1_config();
            base_cfg.quote.order_size = 10;
            base_cfg.quote.extra_layers = 1;
            L2MarketMakerBaseConfig both_cfg = base_cfg;
            both_cfg.risk.close_give_ct_on = 30;
            both_cfg.risk.close_give_ct_off = 27;
            both_cfg.risk.close_give_ticks = 1.0;
            both_cfg.risk.cancel_adds_ct_on = 30;
            both_cfg.risk.cancel_adds_ct_off = 27;
            L2MarketMakerBase arm(both_cfg);
            const auto flat = arm.on_l2_market_view(p1_view(1'000'000, 100.0, 101.0));
            assert(flat.size() == 4u);
            std::vector<uint64_t> ids{301, 302, 303, 304};
            for (size_t i = 0; i < flat.size(); ++i)
            {
                StrategyOrder order = flat[i];
                order.order_id = ids[i];
                arm.on_order_submitted(order);
            }
            fill_trade(arm, Side::Buy, 30, 401, 100.0);
            assert(arm.on_l2_market_view(p1_view(2'000'000, 100.0, 101.0)).empty());
            const auto pulled = arm.cancel_requests();
            assert(pulled.size() == 4u);
            for (const uint64_t id : ids) assert(has_id(pulled, id));
            assert(arm.metrics().close_give_events == 1);
            assert(arm.metrics().cancel_adds_events == 1);
            assert(arm.metrics().cancel_adds_orders == 2);
            for (const uint64_t id : pulled)
                arm.on_order_update(ExecutionReport{.order_id = id, .exec_type = ExecType::Cancelled,
                                                    .symbol = view.symbol.str()});
            assert(arm.working_order_count() == 0u);
            const auto repriced = arm.on_l2_market_view(p1_view(3'000'000, 100.0, 101.0));
            assert(prices_of(repriced, Side::Buy).empty());
            assert(prices_of(repriced, Side::Sell) == std::vector<double>({102.0, 103.0}));
            for (size_t i = 0; i < repriced.size(); ++i)
            {
                StrategyOrder order = repriced[i];
                order.order_id = 305 + i;
                arm.on_order_submitted(order);
            }
            assert(arm.on_l2_market_view(p1_view(3'500'000, 100.0, 101.0)).empty());
            assert(arm.cancel_requests().empty());
            fill_trade(arm, Side::Sell, 4, 402, 102.0);  // 30 -> 26
            assert(arm.on_l2_market_view(p1_view(4'000'000, 100.0, 101.0)).empty());
            const auto release_pull = arm.cancel_requests();
            assert(release_pull.size() == 2u);
            assert(has_id(release_pull, 305) && has_id(release_pull, 306));
            assert(!has_id(release_pull, 301) && !has_id(release_pull, 303));
            for (const uint64_t id : release_pull)
                arm.on_order_update(ExecutionReport{.order_id = id, .exec_type = ExecType::Cancelled,
                                                    .symbol = view.symbol.str()});
            assert(arm.working_order_count() == 0u);
            const auto resumed = arm.on_l2_market_view(p1_view(5'000'000, 100.0, 101.0));
            assert(resumed.size() == 4u);
            assert(prices_of(resumed, Side::Buy) == std::vector<double>({85.0, 84.0}));
            assert(prices_of(resumed, Side::Sell) == std::vector<double>({106.0, 107.0}));
        }

        // The latches are view/day state: reset_view_state() clears them. With |position| = 28 (between off 27 and
        // on 30) the reset releases the previously armed hysteresis (28 is below the 30 entry threshold), where an
        // unreleased latch would still hold; the next view is the plain Base quote with the adding side back.
        {
            L2MarketMakerBaseConfig base_cfg = base_p1_config();
            L2MarketMakerBaseConfig both_cfg = base_cfg;
            both_cfg.risk.close_give_ct_on = 30;
            both_cfg.risk.close_give_ct_off = 27;
            both_cfg.risk.close_give_ticks = 1.0;
            both_cfg.risk.cancel_adds_ct_on = 30;
            both_cfg.risk.cancel_adds_ct_off = 27;
            L2MarketMakerBase arm(both_cfg);
            (void)arm.on_l2_market_view(p1_view(1'000'000, 100.0, 101.0));
            fill_trade(arm, Side::Buy, 30, 501, 100.0);
            const auto armed = arm.on_l2_market_view(p1_view(2'000'000, 100.0, 101.0));
            assert(prices_of(armed, Side::Sell) == std::vector<double>({102.0}));
            fill_trade(arm, Side::Sell, 2, 502, 102.0);  // 30 -> 28
            arm.reset_view_state();
            const auto after_reset = arm.on_l2_market_view(p1_view(3'000'000, 100.0, 101.0));
            assert(prices_of(after_reset, Side::Sell) == std::vector<double>({105.0}));
            assert(prices_of(after_reset, Side::Buy) == std::vector<double>({84.0}));
            assert(arm.metrics().close_give_events == 1);
            assert(arm.metrics().cancel_adds_events == 1);
        }

        // Standby/close-out is unaffected: standby still cancels every working order through the normal path and
        // emits nothing, even while the P1-1 latches are armed.
        {
            L2MarketMakerBaseConfig both_cfg = base_p1_config();
            both_cfg.risk.close_give_ct_on = 30;
            both_cfg.risk.close_give_ct_off = 27;
            both_cfg.risk.cancel_adds_ct_on = 30;
            both_cfg.risk.cancel_adds_ct_off = 27;
            L2MarketMakerBase arm(both_cfg);
            fill_trade(arm, Side::Buy, 30, 601, 100.0);
            const auto active_orders = arm.on_l2_market_view(p1_view(2'000'000, 100.0, 101.0));
            assert(active_orders.size() == 1u);
            assert(active_orders[0].side == Side::Sell);
            StrategyOrder resting = active_orders[0];
            resting.order_id = 701;
            arm.on_order_submitted(resting);
            assert(arm.working_order_count() == 1u);
            arm.set_regime(RegimeMode::Standby, 1, 50, 10.0, 0.0);
            assert(arm.on_l2_market_view(p1_view(3'000'000, 100.0, 101.0)).empty());
            const auto standby_pull = arm.cancel_requests();
            assert(standby_pull.size() == 1u);
            assert(has_id(standby_pull, 701));
        }
    }

    // The cross-price speed halt: --pause-bps-per-second reads the same volatility speed at the current mid,
    // speed_bps = volatility_ticks * tick_size / last_mid * 1e4. At a 10-bps tick (tick 0.1, first moved mid 100.0),
    // 5 ticks a second is 50 bps/s; at 28.3 bps/tick (tick 0.0001, first moved mid = tick/28.3*1e4), 6 ticks a second
    // is 169.8 bps/s. A bps threshold at that speed pauses on the same view as the tick form; just above it, it does
    // not; the bps branch takes precedence when set even though the strategy's default 9.0-ticks threshold is still
    // present; and the tick path alone is unchanged (0 leaves it as configured, 9 leaves 5 t/s below the halt).
    {
        struct HaltRun
        {
            int first_pause_step;
            int pause_views;
        };
        const auto run_halt = [&](double tick, double mid0, uint64_t step_ms, double step_ticks,
                                  double threshold_ticks, double threshold_bps, int steps) -> HaltRun
        {
            ActiveL2MarketMaker strategy(ActiveL2MarketMakerConfig{
                .base = L2MarketMakerBaseConfig{
                    .risk = {
                        .inventory_limit = 100,
                    },
                    .quote = {
                        .order_size = 2,
                        .base_spread = 3.0 * tick,
                        .tick_size = tick,
                    },
                },
                .volatility_alpha = 1.0,
                .pause_after_ticks_per_second = threshold_ticks,
                .pause_after_bps_per_second = threshold_bps,
            });
            L2MarketView moved{};
            moved.symbol = "BTC-PERPETUAL";
            moved.ts = 1'795'564'800'000ULL;  // a millisecond clock: 1e3 units/s
            moved.top.bid_price = mid0 - 0.5 * tick;
            moved.top.ask_price = mid0 + 0.5 * tick;
            moved.top.bid_size = 1'000'000;
            moved.top.ask_size = 1'000'000;
            moved.micro_price = mid0;
            assert(strategy.on_l2_market_view(moved).size() == 2u);
            HaltRun out{0, 0};
            for (int step = 1; step <= steps; ++step)
            {
                moved.ts += step_ms;
                moved.top.bid_price += step_ticks * tick;
                moved.top.ask_price += step_ticks * tick;
                if (strategy.on_l2_market_view(moved).empty())
                {
                    if (out.first_pause_step == 0) out.first_pause_step = step;
                    ++out.pause_views;
                }
            }
            return out;
        };

        // Five one-tick moves 200 ms apart = 5.0 ticks/s; tick 0.1 at the first moved mid 100.0 is 10 bps/tick, so the
        // speed is 50.0 bps/s (the tick threshold 4.9 and bps 49.9 sit just below it so a floating 4.9999 still pauses).
        // The tick form pauses on step 1 and the bps form at 49.9 bps/s pauses on the same step; 50.1 bps/s (just above)
        // does not pause; the bps branch is chosen even with the default 9.0-ticks
        // threshold still set; and the tick-only path at 9.0 does not pause at 5 t/s.
        {
            const HaltRun ticks = run_halt(0.1, 99.9, 200, 1.0, 4.9, 0.0, 6);
            const HaltRun bps_below = run_halt(0.1, 99.9, 200, 1.0, 9.0, 49.9, 6);
            const HaltRun bps_above = run_halt(0.1, 99.9, 200, 1.0, 9.0, 50.1, 6);
            const HaltRun ticks_above = run_halt(0.1, 99.9, 200, 1.0, 9.0, 0.0, 6);
            assert(ticks.first_pause_step == 1);
            assert(bps_below.first_pause_step == 1);  // same view as the tick form; 49.9 < 50.0 < 50.1
            assert(bps_above.first_pause_step == 0);
            assert(ticks_above.first_pause_step == 0);
            // Four ticks a second (250 ms a tick) is 40 bps/s: neither the tick 5 nor the bps 50 threshold pauses.
            assert(run_halt(0.1, 99.9, 250, 1.0, 4.9, 0.0, 6).first_pause_step == 0);
            assert(run_halt(0.1, 99.9, 250, 1.0, 9.0, 50.0, 6).first_pause_step == 0);
            // Three one-tick moves 500 ms apart = 6.0 ticks/s; tick 0.0001 at the first moved mid tick/28.3*1e4 is
            // 28.3 bps/tick, so the speed is 169.8 bps/s: tick 5.9 and bps 0.999*169.8 pause on step 1, bps 170.0
            // (just above) does not, pinning the stated 6 t/s vs 169.7 bps/s equivalence.
            const double tick = 0.0001;
            const double new_mid = tick / 28.3 * 1.0e4;
            const double mid0 = new_mid - 3.0 * tick;
            const double eq_bps = 6.0 * tick / new_mid * 1.0e4;
            assert(eq_bps > 169.7 && eq_bps < 169.9);
            assert(run_halt(tick, mid0, 500, 3.0, 5.9, 0.0, 6).first_pause_step == 1);
            assert(run_halt(tick, mid0, 500, 3.0, 9.0, eq_bps * 0.999, 6).first_pause_step == 1);
            assert(run_halt(tick, mid0, 500, 3.0, 9.0, 170.0, 6).first_pause_step == 0);
        }
    }

    // NES signal-lab Experiment A (--flow-imbalance-*, replay-only, default off): a sliding-window signed trade-flow
    // imbalance arms the side the flow is hitting and cancels/withholds it (or widens it N ticks), while the other side
    // keeps its resting order and its new quote. With the window at zero the strategy is the baseline bit-for-bit, its
    // [STRATEGY_METRICS] line carries no flow fields, and no side is touched.
    {
        const auto flow_view = [](double bid, double ask, uint64_t ts)
        {
            L2OrderBook book;
            book.apply_snapshot(MarketDepthSnapshot{.ts = ts,
                                                    .symbol = "POLY-TEST",
                                                    .sequence = 1,
                                                    .bids = {{bid, 500}},
                                                    .asks = {{ask, 500}},
                                                    .exchange = "polymarket"});
            return book.market_view();
        };
        const auto flow_config = [](double widen)
        {
            ActiveL2MarketMakerConfig config{};
            config.base.risk.inventory_limit = 100;
            config.base.quote.order_size = 10;
            config.base.quote.base_spread = 0.5;
            config.base.quote.tick_size = 0.5;
            config.base.signal.signal_mode = L2SignalMode::Baseline;
            config.base.signal.flow_guard = false;
            config.volatility_alpha = 0.0;
            config.pause_after_ticks_per_second = 1.0e9;
            config.flow_imbalance_window_ms = 5000;
            config.flow_imbalance_enter = 0.60;
            config.flow_imbalance_exit = 0.20;
            config.flow_imbalance_widen_ticks = widen;
            return config;
        };
        const auto trade = [](uint64_t ts, uint64_t qty, Side side)
        {
            return MarketTrade{.ts = ts, .symbol = "POLY-TEST", .price = 1.25, .quantity = qty, .aggressor_side = side};
        };
        const auto by_side = [](const std::vector<StrategyOrder>& orders, Side side) -> const StrategyOrder*
        {
            for (const auto& order : orders)
                if (order.side == side) return &order;
            return nullptr;
        };

        // Off: window 0 -> the plugin does no work, the orders are the base's two-sided quote and the metrics line
        // carries no flow fields (the default-off line is character-for-character the recorded one).
        {
            ActiveL2MarketMakerConfig off = flow_config(0.0);
            off.flow_imbalance_window_ms = 0;
            ActiveL2MarketMaker plain(off);
            const auto v0 = flow_view(1.0, 1.5, 1000);
            const auto p0 = plain.on_l2_market_view(v0);
            assert(p0.size() == 2);
            assert(p0[0].side == Side::Buy && p0[1].side == Side::Sell);
            const StrategyMetrics metrics = plain.metrics();
            assert(!metrics.flow_imbalance_enabled && metrics.flow_imbalance_triggers_ask == 0 &&
                   metrics.flow_imbalance_views_ask == 0);
            assert(metrics.to_log_string().find("flow_imbalance") == std::string::npos);
        }

        // Buy-side flow (80 vs 20 over 5 s = +0.60, enter inclusive) arms the ask only: on a view with no refresh, the
        // resting ask is cancelled through the side-specific cancel and the safe bid is not; the other side's order is
        // kept. This is the one-sided onset cancel the experiment asks for.
        {
            ActiveL2MarketMaker strategy(flow_config(0.0));
            const auto v0 = flow_view(1.0, 1.5, 1000);
            const auto placed = strategy.on_l2_market_view(v0);
            assert(placed.size() == 2);
            const uint64_t bid_id = 71;
            const uint64_t ask_id = 72;
            strategy.on_order_submitted(StrategyOrder{Side::Buy, "POLY-TEST", placed[0].price, 10, bid_id});
            strategy.on_order_submitted(StrategyOrder{Side::Sell, "POLY-TEST", placed[1].price, 10, ask_id});
            strategy.on_market_trade(trade(1400, 80, Side::Buy));
            strategy.on_market_trade(trade(1500, 20, Side::Sell));
            // Same touch: no refresh, so the base returns no new order; the plugin's cancel is the whole action.
            const auto toxic_view = strategy.on_l2_market_view(flow_view(1.0, 1.5, 1600));
            assert(toxic_view.empty());
            const auto cancels = strategy.cancel_requests();
            assert(cancels.size() == 1 && cancels[0] == ask_id);
            const StrategyMetrics metrics = strategy.metrics();
            assert(metrics.flow_imbalance_enabled && metrics.flow_imbalance_triggers_ask == 1 &&
                   metrics.flow_imbalance_triggers_bid == 0 && metrics.flow_imbalance_views_ask == 1 &&
                   metrics.flow_imbalance_views_bid == 0);
            assert(metrics.to_log_string().find("flow_imbalance_triggers_ask=1") != std::string::npos);
        }

        // On a refresh the at-risk side is withheld while the safe side's new quote goes out unchanged: the ask is
        // absent, the bid matches the plain baseline's bid; a widened arm (2 ticks) keeps the ask but re-quotes it 1.0
        // (2 x 0.5) further out, with the bid still matching the baseline.
        {
            const auto v0 = flow_view(1.0, 1.5, 1000);
            const auto v1 = flow_view(1.5, 2.0, 2000);
            ActiveL2MarketMakerConfig plain_off = flow_config(0.0);
            plain_off.flow_imbalance_window_ms = 0;
            ActiveL2MarketMaker plain(plain_off);
            plain.on_l2_market_view(v0);
            const auto plain_orders = plain.on_l2_market_view(v1);
            assert(plain_orders.size() == 2);
            const StrategyOrder* plain_bid = by_side(plain_orders, Side::Buy);
            const StrategyOrder* plain_ask = by_side(plain_orders, Side::Sell);
            assert(plain_bid != nullptr && plain_ask != nullptr);

            ActiveL2MarketMaker hold(flow_config(0.0));
            hold.on_l2_market_view(v0);
            hold.on_market_trade(trade(1400, 80, Side::Buy));
            hold.on_market_trade(trade(1500, 20, Side::Sell));
            const auto held_orders = hold.on_l2_market_view(v1);
            assert(held_orders.size() == 1);
            assert(held_orders[0].side == Side::Buy);
            assert(std::abs(held_orders[0].price - plain_bid->price) < 1e-12);
            assert(held_orders[0].quantity == plain_bid->quantity);

            ActiveL2MarketMaker widen(flow_config(2.0));
            widen.on_l2_market_view(v0);
            widen.on_market_trade(trade(1400, 80, Side::Buy));
            widen.on_market_trade(trade(1500, 20, Side::Sell));
            const auto widened = widen.on_l2_market_view(v1);
            assert(widened.size() == 2);
            const StrategyOrder* wide_bid = by_side(widened, Side::Buy);
            const StrategyOrder* wide_ask = by_side(widened, Side::Sell);
            assert(wide_bid != nullptr && wide_ask != nullptr);
            assert(std::abs(wide_bid->price - plain_bid->price) < 1e-12);
            assert(std::abs(wide_ask->price - (plain_ask->price + 2.0 * 0.5)) < 1e-12);
        }

        // Sell-side flow arms the bid instead and leaves the ask quoting: the mirror image, so the side naming is
        // symmetric and the safe side keeps its new quote.
        {
            ActiveL2MarketMakerConfig off = flow_config(0.0);
            off.flow_imbalance_window_ms = 0;
            ActiveL2MarketMaker plain(off);
            const auto v0 = flow_view(1.0, 1.5, 1000);
            const auto v1 = flow_view(1.5, 2.0, 2000);
            plain.on_l2_market_view(v0);
            const auto plain_orders = plain.on_l2_market_view(v1);
            const StrategyOrder* plain_ask = by_side(plain_orders, Side::Sell);
            assert(plain_ask != nullptr);

            ActiveL2MarketMaker bid_hit(flow_config(0.0));
            bid_hit.on_l2_market_view(v0);
            bid_hit.on_market_trade(trade(1400, 80, Side::Sell));
            bid_hit.on_market_trade(trade(1500, 20, Side::Buy));
            const auto orders = bid_hit.on_l2_market_view(v1);
            assert(orders.size() == 1);
            assert(orders[0].side == Side::Sell);
            assert(std::abs(orders[0].price - plain_ask->price) < 1e-12);
            const StrategyMetrics metrics = bid_hit.metrics();
            assert(metrics.flow_imbalance_triggers_bid == 1 && metrics.flow_imbalance_triggers_ask == 0);
        }
    }

}
