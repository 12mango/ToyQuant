# Engine-decouple layers (`refactor/engine-decouple`)

Owner directive 2026-12-23 17:35 HKT: separate offline branch development from live deployment; split `active_l2` into
four one-way layers behind plugin seams, keeping every mechanism alive and every replay bit-exact. **Branch only: no
merge to `main`, no deploy, no `--ops` while NES R4–R6 and the 12-24 parity land.**

| layer | owns | one-way dependency |
|---|---|---|
| 1. `MarketState & Clocks` | tick bps, rolling vol, activity/turnover clock, L1 depth-depletion rate, diffusion/tick clock rates | none (pure inputs: trade/book/view) |
| 2. `QuotingCore` | `(state, normalized u) -> half-width, skew, soft taper factor`; hosts volscale, ∫u dt budget, soft-in/hard-out, A-S/skew, geometry | -> 1 |
| 3. `RiskGuardrails` | engine-internal state machine: jump, pause_ticks, l5_guard, risk_pause, kill_switch | -> 1 (state only) |
| 4. `SeatEnvelope` | L0_ct(P), lot=1 floor check, per-seat s/e stop/exposure consistency | none |

Host-level `calendar_gate`/`blackout_gate`/`gate_patrol`/`reject_guard` stay **outside** the engine; reduce-only/wind-down
is the session/EOD layer. `max_exposure_usd` is a declared ceiling, **not** a position cap (position cap is L0_ct from
`usd_cap_k`). Cold mechanisms become plugins behind the lightweight hook interface (Phase C); disabled = early-out, no
per-tick allocation or virtual dispatch; flat YAML profiles stay backward compatible.

Status (branch `refactor/engine-decouple`, 2026-12-23):

| step | commit | layer / change | evidence |
|---|---|---|---|
| B1 | `a93ebf8` | `SeatEnvelope` (`seat_envelope.h`): USD envelope arithmetic + s/e constants moved verbatim | compare_step1(_clean).json 20/20 |
| B2 | `aa04a04` | `MarketState & Clocks` (`market_state.h`): tick bps, aging distance, diffusion/tick-scaled tau, activity rate, budget tick rate, sample_median moved verbatim | compare_step2.json 20/20 |
| B3 | `2b15e60` | `QuotingCore` (`quoting_core.h`): E[AS]/delta0, skew curves, clip/budget tapers, P1 clip/room, target notional, layer split moved verbatim; SkewCurve + constants re-exported | compare_step3.json 20/20 |
| B4 | `074bd70` | `RiskGuardrails` (`risk_guardrails.h`): L5 EV/silent, dyn scale/contracts, jump ruler, speed halt, and the `JumpPauseState` jump/pause state machine (window, directional freezes, cooldown, safe-reprice, drift clock) moved verbatim; ActiveL2 holds `jump_state_` and its methods are adapters | compare_step4.json 20/20 |
| C1 | (this commit) | cold-plugin seam (`plugins.h`): `ColdPluginSwitches` (derived from the flat keys; no new YAML), `DepthDepletionPlugin` (500 ms top-five window, per-side retreats, recovery debounce, counters) and `apply_edge_cover_gate` (edge_cover_ticks + markout_cover) moved verbatim and called only when their switch is on | compare_phasec.json 20/20; compare_cold.json 8/8 with cold mechanisms firing |

Phase C coverage (priority order from the owner directive):

| mechanism | status | where |
|---|---|---|
| `depth_depletion` | **covered**: state + detector + retreat clocks + counters behind `DepthDepletionPlugin`; caller applies `cold_switches().depth_depletion`; shared 500 ms window runs only when depth or ML needs it | `plugins.h`, `active_l2_market_maker.h` |
| `edge_cover` / `markout_cover` | **covered**: gate decision + skip counters behind `apply_edge_cover_gate`; caller runs it only when `edge_cover_ticks>0 || markout_cover`; the markout estimate state stays in the base | `plugins.h`, `l2_market_maker_base.h` |
| `own_share_cap` | **partial**: pure P1 clip/room (`p1_clip_contracts`, `adding_room_contracts`) already in QuotingCore (B3); the q_med window state/selector in the base is not yet behind a plugin struct | QuotingCore; base selector pending |
| `dyn_budget` | **partial**: pure I3 scale/contracts (`dyn_scale_from_rv15`, `dyn_contracts`) in RiskGuardrails (B4); the rv15 state and the L_eff/C_eff application in the base are not yet behind a plugin struct | RiskGuardrails; base application pending |
| `wind_down` / `reduce_only_exit` | **uncovered**: pure helpers (`wind_down_progress`, session fraction) still base methods; `reduce_only_exit` is cold/inert in legal `nes_v1` (no wind-down clock) and stays as-is | base pending |
| `max_hold` (+ `hold_skew_ticks`) | **uncovered**: `hold_age_seconds` and the walk-in block still in the base quote build | base pending |
| other cold keys (`onesided_inventory_frac`, `l5_capture/margin`, `amend_*`, `jump_directional`, `jump_safe_reprice`, `jump_ticks`, `dyn_budget_*` params, `kill_switch_reduce_only`, `inventory_shift_ticks` legacy) | **uncovered** (mechanism code alive; `okx_status: cold`/`deprecated` in the registry); `inventory_shift_ticks` is not hard-removed | registry contract only |

The golden baseline (`out/decouple_golden/`, frozen `0305ff7a`) is the bit-exact reference; `tests/decouple_layers_test.cpp`
pins every moved formula and the plugins. Flat YAML profiles are unchanged: every switch is derived from the existing
keys (no new profile block or required field); a profile that does not name a cold key runs exactly the path it ran
before the seam existed (20/20 on the four legal profiles, and 8/8 with depth/edge/markout enabled against
`0305ff7a`).
