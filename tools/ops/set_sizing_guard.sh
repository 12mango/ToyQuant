#!/usr/bin/env bash
# The set-sizing guard: a live seat's size is a tracked-tree change, and the three things the decision rests on are
# printed in one answer -- the tree diff, the params/seat invariants, and the account's 1.0x total.
#
# Owner decision A4 (2026-12-07): tree + guard only, no host-only set-sizing. The host-side half of that is already
# true -- `--ops set-key` refuses a size by name and the seat writer renders from the tracked manifest/profile -- so
# this is the tree-side half: the change is a commit of `profiles/`, `config/seats/`, `config/seats_risk.json`,
# `config/liquidity_floors.json` or the account policy, the gate proves the configurations, and the guard shows the diff
# and the total before the change reaches the host through `--ops seat`. It writes nothing.
#
#   bash tools/ops/set_sizing_guard.sh            # the last commit against its parent
#   bash tools/ops/set_sizing_guard.sh <base>     # a range whose head is HEAD
set -uo pipefail
cd "$(dirname "$0")/../.." || exit 2
SIZING="profiles config/seats config/seats_risk.json config/liquidity_floors.json config/account_policy.yaml config/params_schema.yaml"
if ! git diff --quiet || ! git diff --cached --quiet; then
  echo "set_sizing_guard: the tree has uncommitted changes; a set-sizing is a committed change the guard reads" >&2
  git --no-pager status --short >&2
  exit 1
fi
base=${1:-HEAD~1}
if ! git rev-parse --verify --quiet "$base^{commit}" >/dev/null; then
  echo "set_sizing_guard: '$base' is not a commit" >&2
  exit 2
fi
echo "== the sizing diff ($base..HEAD)"
changed=$(git --no-pager diff --name-only "$base" HEAD -- $SIZING)
if [ -z "$changed" ]; then
  echo "   (no file under the sizing paths changed; this range is not a set-sizing)"
fi
printf '%s\n' "$changed" | sed 's/^/   /'
git --no-pager diff "$base" HEAD -- $SIZING
echo
echo "== the invariants: the configurations against their schema"
python3 tools/gate/check_params.py || { echo "set_sizing_guard: FAIL the configuration invariants" >&2; exit 1; }
echo "== the invariants: the seats against the profiles"
python3 tools/gate/check_params.py --seats || { echo "set_sizing_guard: FAIL the seat invariants" >&2; exit 1; }
echo "== the concurrency vs account_policy max_exposure_to_equity (the owner's 2026-12-07 time-slice rule, threshold 2027-01-03)"
python3 - <<'GUARD_PY'
import sys
from pathlib import Path
sys.path.insert(0, "tools/gate")
import check_params
limits = check_params.policy_limits()
ratio = limits["max_exposure_to_equity"]
timeline = check_params.seat_timeline(Path("config/seats_risk.json"))
for name in sorted(timeline["peaks"]):
    print(f"   {name:4s} peak {timeline['peaks'][name]:8.2f} USD")
first, last, names, peak_usd = timeline["max"]
limit = ratio * timeline["equity"]
print(f"   max concurrent peak {peak_usd:.2f} USD ({peak_usd / timeline['equity']:.3f}x of the "
      f"{timeline['equity']:.2f} USD equity) at {check_params._clock_text(first)}-{check_params._clock_text(last)} "
      f"({', '.join(names)}); policy limit {ratio:g}x = {limit:.2f} USD")
if peak_usd > limit + 1e-9:
    print(f"   margin needed: {peak_usd - limit:.2f} USD -- top up the equity to at least {peak_usd / ratio:.2f} USD")
raise SystemExit(0 if peak_usd <= limit + 1e-9 else 1)
GUARD_PY
if [ "$?" -ne 0 ]; then
  echo "set_sizing_guard: FAIL the max concurrent peak is over the account_policy exposure bound -- top up the equity (the margin line above), do not cut a seat's clip/cap" >&2
  exit 1
fi
echo "== done: the diff is in the tree, the invariants hold, the concurrency is inside the policy exposure bound"
echo "   next: commit -> the gate -> \`--ops seat <seat>\` (the render + the window-timer sync)"
