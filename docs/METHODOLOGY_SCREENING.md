# The screening funnel: four stages, and the four things that stay a choice

This page is the rule a new window, seat or size is judged by, and it says what the rule cannot do. It replaces the six
clauses of 2026-11-29 (`fills >= 25`, `thin days <= 15 percent`, leave-one-out positive, the best day's share, `CE(0.02)`
and the positive-day share) as the **deciding** arithmetic: those clauses stay in the record and in
`tools/study/window_admission.py`, which still re-derives every row they closed, but a candidate measured from now on is
decided here. The arithmetic is `tools/study/significance.py`; the numbers in this page were measured on 2026-11-29 and
are not pinned, because their input is the generated `out/windows` tree.

## Stage 0: the physical floor

A passive fill earns the distance it was quoted at and pays the maker fee and the adverse selection it was picked off by:

    E[pi] = delta - E[AS(tau)] - f_maker

so a quote can pay its fee only from `k_min` ticks out, with `P` the mid and `tickSz` the instrument's tick:

    k_min = ceil(f_maker * P / tickSz)

* **UP at 0.19 with a 0.0001 tick**: `ceil(0.0002 * 0.19 / 0.0001) = 1`. One tick is 5.26 bps, so the fee is 0.38 of a
  tick and the floor is one.
* **CT at a 0.0001 tick on a 1.3 price**: about 3 ticks, because one tick there is 0.77 bps.
* **The floor is necessary and not sufficient.** Measured on UP: a quote at one tick is *exactly* the fee, and the
  recorded row is that quoting at the touch (2 to 3 ticks) read +2.01 to +3.12 closed at zero latency and lost from 10 ms
  on. So `k_min` cannot stand in for a turnover floor, and it is not the screen that refused `SSV` (14 fills a window at
  one tick), `CT` (2 to 12) or `OL` (13 at three ticks, fees exactly 2.00 bps on all seven days) -- **those were refused on
  turnover**, which is what Stage 1's power requirement has to price.

## Stage 1: significance, with the multiple-testing hurdle

The return of one seat on one day is its net dollars over the capital the seat was given **before** the run
(`Cap` registered, not the peak inventory):

    r_t = NetPnL_t / Cap,  t = 1..T,  a zero-fill day kept as r_t = 0

The Sharpe ratio of the series is `SR = mean(r) / sd(r)`, per observation (a **daily** SR; annualising it first and then
using the formula below is the standard way to get the error wrong). Under skewness and kurtosis the standard error is
Mertens (2002):

    sigma(SR) = sqrt( (1 - skew*SR + (kurt - 1)/4 * SR^2) / (T - 1) )

with `skew` the third standardised moment and `kurt` the **raw** fourth moment (3 for a normal). The best of `N`
zero-skill candidates shows, in expectation, the maximum of `N` draws (Bailey and Lopez de Prado, 2014):

    SR0 = sd(SR_n) * [ (1 - g) * Phi^-1(1 - 1/N) + g * Phi^-1(1 - 1/(N e)) ],  g = 0.5772

and the deflated ratio is `DSR = Phi((SR - SR0) / sigma(SR))`, which must exceed `1 - alpha` to admit the candidate.

**This stage does not replace the clauses it demotes, and the measurement says why.** Run on the 49 series in
`out/windows` at `alpha = 0.10`, `N = 49`:

| series | T | SR/day | skew | kurt | SE | DSR |
|---|---:|---:|---:|---:|---:|---:|
| `b2-1330-1530` (**the live window**) | 28 | 0.255 | -1.30 | 6.12 | 0.229 | **0.181** |
| `b2-1230-1430` | 28 | 0.589 | 0.57 | 2.92 | 0.175 | 0.763 |
| `b8-up-1230-1530` (3 h) | 28 | 0.611 | 0.58 | 2.90 | 0.175 | 0.801 |
| `b2-1130-1430` (3 h) | 28 | 0.348 | 1.06 | 5.59 | 0.169 | 0.247 |
| `b5-blur-28d-100ms` | 7 | 0.488 | 1.36 | 3.90 | 0.291 | 0.533 |
| `b9-pros-28d-100ms` | 28 | -0.134 | -4.34 | 21.97 | 0.138 | 0.000 |

`significance: 0 of 49 pass at alpha=0.1, trials=49, hurdle SR0=0.464`. Three things follow, and they are the conditions
on this stage rather than footnotes:

1. **A constant `Cap` cancels.** `SR`, the skewness and the kurtosis are invariant to a constant divisor, so "divide by
   the capital base" changes nothing in Stage 1; `Cap` matters in Stages 2 and 3, where seats are summed.
2. **`SR0`'s variance is the trials' own dispersion, and it mixes skill into the null.** With 49 series of which many are
   negative, `sd(SR_n)` is set by the bad trials and the hurdle is 0.46 a day -- about 1.8 times the live window's own
   SR. **A strategy below that hurdle cannot pass at any sample size**, because the standard error shrinks with `T` and the
   hurdle does not. `N` must count **independent** trials: `b1`'s atoms are contained in `b2`'s windows and `b8` repeats
   three of them, so the count here is far below 49.
3. **The sample is small enough that the test has little power, and the ranking it produces contradicts the record.**
   The funnel puts `12:30-14:30` (0.763) and the three-hour `12:30-15:30` (0.801) above the live window (0.181), while the
   recorded clauses refused both (thin days 21.4 percent, `CE(0.02)` 13.29 against 14.75). A cutover that did not say
   this would be replacing one unexamined rule with another.

## Stage 2: the incremental condition

A candidate `j` joins the portfolio `P` at weight `w_j`. The portfolio Sharpe's derivative at `w_j = 0` is

    d SR_port / d w_j = (sigma_j / sigma_P) * (SR_j - rho * SR_P)

so a small position raises the portfolio's risk-adjusted return exactly when `SR_j > rho * SR_P`. Two corrections make
it admissible, and both are measured rather than argued:

* **The weight cannot be negative and cannot be zero.** A seat is long-only and the venue's lot size makes its position
  finite, so the condition is `SR_j > max(0, rho * SR_P)`. Without the `max`, a candidate with `SR = -0.055` passes
  against a `rho = -0.44` baseline -- measured on `b1-00`, and it is the difference between a derivative and a decision.
* **`rho` is estimated, and at `T = 28` its own standard error is about `(1 - rho^2) / sqrt(T)`.** At `rho = 0.2` that
  is 0.18, so the condition is a screen: it says which candidates are worth a live seat, not which one is proven.

## Stage 3: the weights, and why they are inert at this account's size

Log utility maximisation gives `w = Sigma^-1 mu` with no risk-aversion constant, and two literature-standard repairs for
the fact that `mu` and `Sigma` are estimated on `T` days: Ledoit and Wolf (2004) shrinks the covariance toward its
diagonal at an analytic intensity, and Kan and Zhou (2007) discounts the weight by a factor that falls as `T` falls or
the number of seats rises:

    c = (T - K - 2) / T * SR_p^2 / (SR_p^2 + K / T)

with `L_max` the survival ceiling applied afterwards. **On this account the term is inert**: one contract is the venue's
minimum, the fee floor per order binds at 0.72 USD a window, and the continuous optimum is between the two -- so the
weight it computes is not reachable and the binding constraints are the venue's, not the portfolio's. The formula is
recorded because the seat count will grow; it is not quoted as a recommendation until then.

## What stays a choice: four inputs, not two

| input | what it is | who sets it |
|---|---|---|
| `alpha` | the significance level | the owner, before the run |
| `N` | what counts as **one independent** trial | the owner, and it only rises |
| `Cap` | the capital a seat is given, per seat | the owner, before the run |
| `L_max` | the survival leverage ceiling | the owner, from the venue's maintenance margin |

Two more are choices even though they are not numbers: the **objective** (log utility here, `CE(0.02)` in the record) and
the **horizon** (one day, because that is the resolution the sweep writes). A page that lists only `alpha` and `L_max`
hides two of the four numbers that decide the answer.

## The fourth kind of threshold: feasibility

Not every threshold is a preference or a statistic; some are **what the test needs to have power**. Given `alpha`, the
effect the test is looking for, and the standard error's own dependence on `T` and on the fill count, a minimum sample
follows -- and that derivation is what should replace the flat 25-fill floor. It is written here as the requirement and
not as the formula because the target effect has not been registered yet; until it is, the 25 stays a report column, not a
verdict.

## Status

- `tools/study/significance.py` computes Stages 1 and 2 (SR, Mertens SE, DSR, the marginal test) and carries a self-test
  with hand-computable cases. It refuses a CSV whose dollars cannot be read, by name.
- `tools/study/window_admission.py` keeps the six recorded clauses and now says in its own output that they are the
  record's arithmetic, not the rule for new candidates.
- The first run is the table above: **0 of 49**, the live window at 0.181, and a ranking that disagrees with the recorded
  window verdict. That disagreement is the next measurement, and it is registered in `docs/ROADMAP.md` rather than
  settled here.
- A candidate is adjudicated by this funnel once `alpha`, `N` and `Cap` are written in its ROADMAP card. Moving an
  **existing** verdict needs the divergence explained first, which is the rule the frontier map already carries.

Sources: Glosten and Milgrom (1985); Avellaneda and Stoikov (2008); Lo (2002) and Mertens (2002) for the non-normal
Sharpe standard error; Bailey and Lopez de Prado (2014) for the deflated Sharpe ratio; Markowitz (1952) for the marginal
condition; Ledoit and Wolf (2004); Kan and Zhou (2007); Kelly (1956).
