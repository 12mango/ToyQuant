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

Status: **Phase B step 1** moved the USD envelope arithmetic (`usd_cap_l_max_usd`, `usd_cap_contracts`,
`usd_cap_linked_loss_usd`, `usd_cap_linked_exposure_usd`, the s/e constants) verbatim into `seat_envelope.h`;
`iteration_policy.h` re-exports the same names so no call site moved and the arithmetic/types/order are unchanged.
`tests/decouple_layers_test.cpp` pins it; the golden baseline (`out/decouple_golden/`) is the bit-exact reference.
