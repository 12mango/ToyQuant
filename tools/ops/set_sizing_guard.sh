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
echo "== the 1.0x total (the owner's authority; the 750 USD / 1.5x policy is the backstop)"
python3 - <<'PY'
import json
from pathlib import Path
data = json.loads(Path("config/seats_risk.json").read_text())
total = 0.0
for name, row in data["seats"].items():
    share = float(row["share"])
    total += share
    print(f"   {name:4s} share {share:.4f}  peak {float(row['peak_contracts']):.0f} contracts  "
          f"mark {float(row['mark'])}")
equity = float(data.get("equity_usd", 0.0))
print(f"   total {total:.4f}x of the {equity:.2f} USD equity")
raise SystemExit(0 if total <= 1.0 + 1e-9 else 1)
PY
if [ "$?" -ne 0 ]; then
  echo "set_sizing_guard: FAIL the total share is over the 1.0x authority" >&2
  exit 1
fi
echo "== done: the diff is in the tree, the invariants hold, the total is inside 1.0x"
echo "   next: commit -> the gate -> \`--ops seat <seat>\` (the render + the window-timer sync)"
