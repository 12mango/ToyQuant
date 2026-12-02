#!/usr/bin/env bash
# Enable one seat as one sequence: the live mark, the limit solved from it, the read-only account probe, the coupling
# check, the profile install (the host derives again at its own mark) and the short self-check. Any step's failure stops
# the sequence.
#
# It never writes the seat's venue trio or its key: those are the operator's files. It **refuses** when the seat's
# effective order leg is not the live venue, because such a seat would trade the demo or nothing at all.
#
#   tools/ops/seat_activate.sh --seat nes --profile profiles/nes_v1.yaml --dry-run
#   tools/ops/seat_activate.sh --seat nes --profile profiles/nes_v1.yaml
#
# The dry run does everything read-only -- the mark, the limit, the probe, the couplings -- and stops before the install.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT" || exit 1
SEAT=1
PROFILE=""
SIGMA=0.10023
CAP_MULTIPLE=2
DRY=0
while [ $# -gt 0 ]; do
    case "$1" in
        --seat) SEAT=${2:-}; shift 2 ;;
        --profile) PROFILE=${2:-}; shift 2 ;;
        --sigma) SIGMA=${2:-}; shift 2 ;;
        --cap-multiple) CAP_MULTIPLE=${2:-}; shift 2 ;;
        --dry-run) DRY=1; shift ;;
        -h|--help) sed -n '2,17p' "$0"; exit 0 ;;
        *) echo "seat_activate: unknown argument $1" >&2; exit 2 ;;
    esac
done
[ -n "$PROFILE" ] && [ -f "$PROFILE" ] || { echo "seat_activate: name an existing --profile profiles/*.yaml" >&2; exit 2; }
D="bash tools/ops/dispatch_deploy.sh"
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
step() { echo "=== seat_activate seat=$SEAT $1 $(date -Is)"; }

# 1. The mark, the instrument's contract size and the limit the budget solves to, in one read of the venue's public API.
step "mark and limit"
read -r symbol mark ct_val cap layers clip limit <<< "$(python3 - "$PROFILE" <<'PY'
import math, sys
sys.path.insert(0, "tools/live")
import live_config as lc
import venue_context as vc
values = lc.parse(open(sys.argv[1], encoding="utf-8").read(), sys.argv[1])
symbol = values[("engine", "symbol")]
mark = float(vc.public_json("/api/v5/public/mark-price?instId=" + symbol)["data"][0]["markPx"])
spec = vc.public_json("/api/v5/public/instruments?instType=SWAP&instId=" + symbol)["data"][0]
ct_val = float(spec["ctVal"])
cap = float(values.get(("engine", "max_exposure_usd")) or 0)
layers = float(values.get(("engine", "extra_layers")) or 0)
clip = float(values.get(("engine", "order_size")) or 0) / (ct_val * 1e6)
limit = math.floor(cap / (mark * ct_val)) - (1 + layers) * clip
print(symbol, mark, ct_val, cap, layers, clip, limit)
PY
)" || { echo "seat_activate: could not read the mark/spec for the profile" >&2; exit 1; }
if [ "$(python3 -c "print($limit < 0)")" = "True" ]; then
    echo "seat_activate: the mark $mark leaves no room inside $cap USD with $((layers+1)) clips; refusing" >&2
    exit 1
fi
echo "seat_activate: $symbol mark=$mark ctVal=$ct_val cap=$cap layers=$layers clip=$clip -> limit=${limit} contracts"

# 2. The read-only account probe on the host: permission list, account level, position mode, USDT cushion, leverage.
step "account probe"
$D run --ops account --seat "$SEAT" || { echo "seat_activate: the account probe did not dispatch" >&2; exit 1; }
$D wait ops.yml >/dev/null || { echo "seat_activate: the account probe did not finish" >&2; exit 1; }
$D logs ops.yml 2>/dev/null | sed 's/\x1b\[[0-9;]*m//g' | grep '"cmd": "config"' | sed 's/^[^{]*//' | tail -1 > "$WORK/probe.json"
if [ ! -s "$WORK/probe.json" ]; then
    echo "seat_activate: the account probe printed no JSON -- refusing (a probe that cannot answer is not a pass)" >&2
    exit 1
fi
read -r perm acct_lv pos_mode avail eq lever <<< "$(python3 - "$WORK/probe.json" <<'PY'
import json, sys
row = json.load(open(sys.argv[1], encoding="utf-8"))
balance = row.get("balance") or {}
lever = (row.get("leverage") or [{}])[0].get("lever", "-")
print(row.get("perm", "-"), row.get("acctLv", "-"), row.get("posMode", "-"),
      balance.get("availBal", "0"), balance.get("eq", "0"), lever)
PY
)" || { echo "seat_activate: the account probe's JSON did not parse" >&2; exit 1; }
echo "seat_activate: perm=$perm acctLv=$acct_lv posMode=$pos_mode availBal=$avail equity=$eq leverage=$lever"
case "$perm" in *trade*) : ;; *) echo "seat_activate: the key's permission list is '$perm' and does not include trade" >&2; exit 1 ;; esac
python3 -c "import sys; sys.exit(0 if float('$acct_lv') >= 2 else 1)" || { echo "seat_activate: account level $acct_lv is below the swap level" >&2; exit 1; }
python3 - "$avail" "$cap" "$CAP_MULTIPLE" <<'PY' || { echo "seat_activate: the USDT cushion $avail is below $CAP_MULTIPLE x the $cap USD exposure cap" >&2; exit 1; }
import sys
sys.exit(0 if float(sys.argv[1]) >= float(sys.argv[2]) * float(sys.argv[3]) else 1)
PY

# 3. The couplings on the profile with the derived limit, at the mark and the account's own equity.
step "couplings"
python3 - "$PROFILE" "$WORK" "$limit" <<'PY'
import re, sys
source, out, limit = sys.argv[1], sys.argv[2], sys.argv[3]
text = open(source, encoding="utf-8").read()
text, count = re.subn(r"(?m)^(\s*inventory_limit:\s*)\d+\s*$", lambda m: m.group(1) + limit, text)
if count != 1:
    sys.exit(f"{source}: {count} inventory_limit line(s)")
open(out + "/profile.yaml", "w", encoding="utf-8").write(text)
PY
python3 tools/gate/check_params.py --profile "$WORK/profile.yaml" --equity "$eq" --price "$mark" --sigma "$SIGMA" \
    --k 2.0 --beta 0.05 --ct-val "$ct_val" || { echo "seat_activate: the couplings refused the derived pair" >&2; exit 1; }

# 4. The seat's effective order leg: the live venue and live=1, or the operator's trio is not in force yet.
step "seat's own venue"
$D run --ops seats || { echo "seat_activate: the seats read did not dispatch" >&2; exit 1; }
$D wait ops.yml >/dev/null || { echo "seat_activate: the seats read did not finish" >&2; exit 1; }
# The tail must be long enough to hold the seat's own block, not just the table at the end: `logs` defaults to 40
# lines, and a 40-line tail of the seats inventory carries seat 1 and the summary but not `seat=$SEAT`. Measured
# 2026-12-02 03:39Z: the venue step read nothing and refused a seat whose own run said `venue=wss://ws.okx.com`
# `live=1`. 600 lines is the whole inventory on two seats.
# `logs` prefixes every line with the runner's `2026-…Z` timestamp, and the parse below is anchored at the line
# start: without this strip it reads nothing and the enablement refuses a seat whose own run printed the production
# venue (measured 2026-12-02 03:53Z). The strip is also what makes `grep -A`'s block parseable.
TAIL_LINES=600 $D logs ops.yml 2>/dev/null | sed 's/\x1b\[[0-9;]*m//g' \
    | sed -E 's/^ *[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9:.]+Z +//' \
    | grep -A 6 -E "seat=$SEAT( |$)" > "$WORK/seat.txt" || true
seat_venue=$(sed -n 's/^ *venue=//p' "$WORK/seat.txt" | tail -1)
seat_live=$(sed -n 's/^ *live=//p' "$WORK/seat.txt" | tail -1)
echo "seat_activate: seat=$SEAT venue=${seat_venue:-?} live=${seat_live:-?}"
case "$seat_venue" in *wspap.okx.com*|*wssap.okx.com*) echo "seat_activate: seat $SEAT's order leg is still the demo venue; name the production trio in its env and re-run" >&2; exit 1 ;; esac
[ "${seat_live:-}" = "1" ] || { echo "seat_activate: seat $SEAT's RELAY_ORDER_LIVE is '${seat_live:-?}', not 1" >&2; exit 1; }

if [ "$DRY" = 1 ]; then
    step "dry run complete: mark, limit, probe, couplings and venue are green; the profile was not installed"
    exit 0
fi

# 5. The install: the host derives the limit at its own mark again (the same formula, seconds later) and validates the file.
step "install the profile"
$D run --ops profile --seat "$SEAT" --profile "$PROFILE" || { echo "seat_activate: the profile install did not dispatch" >&2; exit 1; }
$D wait ops.yml >/dev/null || { echo "seat_activate: the profile install did not finish" >&2; exit 1; }
$D logs ops.yml 2>/dev/null | sed 's/\x1b\[[0-9;]*m//g' | grep -E 'derived at mark|is the profile from|refused|Error' | tail -5

# 6. The short self-check: the preflight asks what tonight's session would do, and the seat probe starts the pair
# off-window for a few seconds.
step "preflight"
$D run --ops preflight || { echo "seat_activate: the preflight did not dispatch" >&2; exit 1; }
$D wait ops.yml >/dev/null || { echo "seat_activate: the preflight did not finish" >&2; exit 1; }
$D logs ops.yml 2>/dev/null | sed 's/\x1b\[[0-9;]*m//g' | grep -E 'preflight:|OK|refused|FAIL' | tail -8
step "seat probe"
$D run --ops seat-probe --seat "$SEAT" || { echo "seat_activate: the seat probe did not dispatch" >&2; exit 1; }
$D wait ops.yml >/dev/null || { echo "seat_activate: the seat probe did not finish" >&2; exit 1; }
$D logs ops.yml 2>/dev/null | sed 's/\x1b\[[0-9;]*m//g' | grep -E 'seat_probe:|stopped at|active|refused|FAIL' | tail -8
step "enabled: $SEAT on $symbol, limit=$limit contracts at mark=$mark"
