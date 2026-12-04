# The research map

One page, four quadrants: what is **frozen**, what is **sealed and why**, what **waits on the outside**, and the
**gates** that decide whether a line moves. It is the index the record's time line (`archive/studies.md`), the entity
cards (`private/docs/symbols/`) and the Retrospective point into; a closure here names its kind from the
[Retrospective](RETROSPECTIVE.md): arithmetic, method, restriction or defect.

## 1. Frozen base

| what | state | the evidence |
|---|---|---|
| the engine (`src/`) | frozen: no strategy-kernel change without a registered bar | the gate tiers (`smoke`, `code`, `docs`, `fast`, `full`) and the seven-day replay contract |
| the supported configuration | OKX `UP-USDT-SWAP`, 12:30-15:30Z, `active_l2`, 2/5 bps, the frozen cell (3-tick spread, 1-tick refresh, 100 ms wire, 40 s debounce, settle) | the 28-day campaign and the live record |
| the live seat | **locked** (`live=0`, data-only): the window's public feed is captured, no orders are placed | the window capture and the new-listing recorder, both in systemd |
| the publication boundary | a live number stays in `private/`; a page here carries the method | the leak scan in the gate |

A new line starts in Python under `research/` (or `tools/study/` when a page cites it), never by teaching the engine a
new strategy.

## 2. Permanently sealed, with the death reason

| line | how it died | kind |
|---|---|---|
| the non-UP maker windows (the 18:30-21:30Z campaign) | the carry dominated the spread: the campaign's CE was negative for the windows that were not UP, and the fee is 2 bps a side | arithmetic |
| the **NES** seat | the 28-day campaign's CE was -8.07 bps at five contracts against UP's +13.37 at ten; the backtest line never reproduced live; retired 2026-12-03 | method |
| **PROS** | a 1.43 bps tick against a 2 bps fee; the frozen cell's mean was negative, and the variant that was positive was not the registered bar | arithmetic |
| **TRUMPUSDT** | a one-tick book loses on adverse selection, not on the wire: negative before the fee at the 10 ms band; a rebate above the measured cost would be needed | method |
| the queue/gate experiments (`l2_onesided`, the wind-down close, the tox screens, `signal_burst`, `trade_imbalance`) | chasing the toxic flow (markout worse than the control), a close cost above the settle path, an in-sample-only burst, a three-month CE of 0.85 | method |
| the BTC **leader-state** gate | found in the seven-day sample; **reversed** on twenty-one unseen days; closed 2026-11-28 | method |
| the **cross-venue oracle** | UP is OKX-only (verified 2026-12-04), so the same-instrument oracle does not exist; the cross-asset lead-lag is 0.06 bps | restriction |
| the **pre-window timing** | the amplitude proxy was refuted by the real P&L (the largest amplitude day was profitable); the weekend/holiday hypothesis was refuted by the money; only the N=1 blackout insurance remains | method |
| the venue screens (**Binance TradFi**, **Hyperliquid HIP-3**, **OKX COIN-M**) | fee-free width exists but the flow and the adverse selection do not: every market's 5 s markout was negative or its flow below the floor | arithmetic |
| the **daily pair line** (2026-12-04) | the pre-registered stationarity filter left **zero of eight** economically homogeneous pairs inside the two-week holding: the daily spreads' half-lives are 57-368 days; the feasibility floor of four missed, so no grid and no OOS read ran | method |

## 3. External wait queue

| trigger | what it unblocks | the bar |
|---|---|---|
| the 12-02/12-03 400-level archives (the venue's portal, T+N) | the 100 ms `sim_vs_real` of the first live loss: is the ten-times gap between the live day and the replay's worst a sample difference or a simulator that understates the tail? | the replay's decomposition reconciles |
| the 20/200 capital band | the stop clamp's size at 20 contracts; not recomputed while the seat is locked | the account's equity against the band |
| the next **pure-crypto** listing | the new-listing recorder's first full window (stocks, ADRs, ETF trusts and commodities are filtered) | a listing's first week captured without gaps |
| the 1.35x fill calibration | a size step after a re-open | ten to fifteen live days |
| multi-year **funding and OI** | a funding-carry study over cycles; the venue's free history serves about 92 days of settlements and about 60 days of hourly OI (measured 2026-12-04) | a free source that reaches two years |

## 4. Decision gates

- **Re-open the seat.** The owner's. The inputs: the 12-03 replay verdict, the capture's integrity, and the blackout
  gate's own log — the seat does not start itself while the lock names it.
- **The mid-frequency line (Track B): closed on its one OOS read (2026-12-04).** The registered bar was a double-side
  **taker** cost of 12-15 bps including a slippage buffer (never a maker fee in a backtest), the last 12 months locked
  as unseen, no machine learning, at most 2-3 parameters, a ±25-30% plateau and no concentration. The cross-sectional
  momentum passed the IS bar and the significance gate; the one authorized OOS read then failed three of its four
  clauses -- the returns were not positive under both costs and both funding tiers, the drawdown was about twice the
  25 percent bar, and the tradeable sub-pool was negative -- because the IS return was the long-alt momentum of a bull
  sample and the long leg reversed in the OOS. The line is closed as a **method** closure: a re-open needs a changed
  state, resolution, execution or holding with a new registered bar, never a threshold retune.
- **The N=1 blackout insurance.** BTC's four-hour range before the window at or above 8% skips the window. It is
  labelled common-sense insurance, not a validated rule: one day in sixty triggered it, and a sample of one is not
  evidence.
