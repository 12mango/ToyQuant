#!/usr/bin/env bash
# One seat's config, written from a profile the tree carries: the file the unit reads is a derived copy of the profile
# (its `inventory_limit` solved at the live mark, and its `record_orders` pointed at the seat's own prefix -- seat 1 keeps
# the plain one), validated by the same reader the unit's ExecStartPre runs, and the file it replaces is kept as
# `<name>.bak-profile`. The profile it is given is never rewritten.
#
#   sudo bash /opt/toyquant/deploy/install_profile.sh nes /tmp/toyquant-profile.yaml
#   sudo bash /opt/toyquant/deploy/install_profile.sh 1 /tmp/toyquant-profile.yaml   # seat 1: live.yaml/live.env
#   bash deploy/install_profile.sh --self-test
#
# The ceiling it writes comes from the seat env's EXPOSURE_CAP_SOURCE: `share` (default, the 2026-12-06 split:
# equity x EXPOSURE_SHARE, which replaces the profile's max_exposure_usd) or `profile` (the profile's declared
# max_exposure_usd kept verbatim; no equity read; EXPOSURE_SHARE named as ignored). See docs/LIVE_OPS.md.
#
# Why it is not `--ops seat`: that writer renders a seat from the template and a spec (instrument, ports, ceiling). A
# profile is the whole file -- the window clocks, the halt, the layers -- and the only things that change between a
# profile and the running seat are which file the unit reads, the size the live mark derives, and the seat's own
# order-record prefix (measured 2026-12-06: without that overlay every seat wrote the plain
# `/var/lib/toyquant/live_orders.csv`, so the `--seat <name>` record reader found nothing).
set -u

ETC_DIR=${ETC_DIR:-/etc/toyquant}
SERVICE_USER=${SERVICE_USER:-toyquant}
OWNER_GROUP=${OWNER_GROUP-$SERVICE_USER}
READER=${READER:-/opt/toyquant/tools/live/live_config.py}
PROBE=${PROBE:-/opt/toyquant/tools/live/okx_probe.py}
RUNUSER=${RUNUSER-runuser}
# The file this process installs is a **derived copy**, never the operator's profile: the source may be a scp'd file the
# install account cannot write (measured 2026-12-02: the in-place rewrite read it and then failed `open(..., "w")` with
# EACCES), and a local run against `profiles/*.yaml` must not dirty a tracked file.
DERIVED=""
trap 'if [ -n "$DERIVED" ]; then rm -f "$DERIVED"; fi' EXIT

check() {  # check <file>: the reader the unit's ExecStartPre runs, as the account that will read it
  local file=$1 out
  if [ -n "$RUNUSER" ] && ! "$RUNUSER" -u "$SERVICE_USER" -- test -r "$file" 2>/dev/null; then
    echo "install_profile: $SERVICE_USER cannot read $file ($(stat -c '%a %U:%G' "$file" 2>/dev/null))" >&2
    return 1
  fi
  if ! out=$(python3 "$READER" --check "$file" 2>&1); then
    echo "install_profile: live_config.py refused $file by name:" >&2
    printf '%s\n' "$out" >&2
    return 1
  fi
}

# **Seat 1 is the plain unit's pair.** `toyquant-live.service` reads `/etc/toyquant/live.yaml` and `/etc/toyquant/live.env`;
# every other seat is `live-<seat>.yaml`/`live-<seat>.env` behind `toyquant-live@<seat>.service`. Spelling `live-$seat.*`
# for every name wrote `/etc/toyquant/live-1.yaml` on 2026-12-02, which no unit reads: the window kept the committed
# 500,000,000 while the derived 440,000,000 sat inert in the orphan. Both the contract-size read and the install target go
# through this one mapping, because a second spelling is a second file.
seat_yaml() { case "$1" in 1) printf '%s' "$ETC_DIR/live.yaml" ;; *) printf '%s' "$ETC_DIR/live-$1.yaml" ;; esac; }
seat_env() { case "$1" in 1) printf '%s' "$ETC_DIR/live.env" ;; *) printf '%s' "$ETC_DIR/live-$1.env" ;; esac; }

derive() {  # derive <seat> <profile>: rewrite inventory_limit at the live mark, or refuse
  local seat=$1 profile=$2 symbol ct_val mark limit
  symbol=$(python3 - "$READER" "$profile" <<'PY'
import sys
sys.path.insert(0, __import__("os").path.dirname(sys.argv[1]))
import live_config as lc
values = lc.parse(open(sys.argv[2], encoding="utf-8").read(), sys.argv[2])
print(values.get(("engine", "symbol"), ""))
PY
)
  [ -n "$symbol" ] || { echo "install_profile: $profile names no engine.symbol, so the mark cannot be read" >&2; return 1; }
  # The contract size is the seat's own fact (the relay's env), not a guess: the invariant is priced per contract.
  ct_val=$(sed -n 's/^[[:space:]]*\(export[[:space:]]\{1,\}\)\{0,1\}RELAY_CONTRACT_SIZE=//p' "$(seat_env "$seat")" 2>/dev/null | tail -1)
  # The seat file is not the only place the fact may live: the units load the shared file first, and the venue's own
  # instrument table carries the same number. Measured 2026-12-02: UP's live-1.env had no line, the install refused,
  # and the fat-finger setting had to take the set-key path instead. Read the unit's order, then the venue.
  [ -n "$ct_val" ] || ct_val=$(sed -n 's/^[[:space:]]*\(export[[:space:]]\{1,\}\)\{0,1\}RELAY_CONTRACT_SIZE=//p' "$ETC_DIR/live.env" 2>/dev/null | tail -1)
  if [ -z "$ct_val" ]; then
    ct_val=$(python3 - "$symbol" <<'PYCODE'
import json, sys, urllib.request
url = "https://www.okx.com/api/v5/public/instruments?instType=SWAP&instId=" + sys.argv[1]
request = urllib.request.Request(url, headers={"User-Agent": "Mozilla/5.0"})
with urllib.request.urlopen(request, timeout=15) as answer:
    row = (json.loads(answer.read().decode()).get("data") or [{}])[0]
print(row.get("ctVal", ""))
PYCODE
)
  fi
  [ -n "$ct_val" ] || { echo "install_profile: $symbol's contract size is in neither env file nor the venue's instrument table; the derived limit needs it" >&2; return 1; }
  if [ -n "${TOYQUANT_PROFILE_MARK:-}" ]; then
    mark=$TOYQUANT_PROFILE_MARK
  else
    mark=$(python3 - "$symbol" <<'PY'
import json, sys, time, urllib.request
last = ""
# Three tries, and the failure is printed: the first live run (2026-12-01) exited with a bare "could not read", which
# names the symptom and not whether it was DNS, TLS, the venue's answer or a timeout -- and the install then refused
# for the right reason with no evidence of why.
for attempt in range(3):
    try:
        # The venue's edge answers a bare `Python-urllib` with 403 (measured 2026-12-01 16:14Z on the host); the probe
        # and the window tool both name themselves, and this fetch has to too.
        request = urllib.request.Request(f"https://www.okx.com/api/v5/public/mark-price?instId={sys.argv[1]}",
                                         headers={"User-Agent": "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) "
                                                    "Chrome/123.0 Safari/537.36"})
        with urllib.request.urlopen(request, timeout=20) as response:
            print(json.load(response)["data"][0]["markPx"])
            raise SystemExit(0)
    except Exception as error:  # noqa: BLE001 -- the message is the point; the retry is the policy
        last = f"{type(error).__name__}: {error}"
        time.sleep(2)
print(f"install_profile: the mark fetch failed three times: {last}", file=sys.stderr)
sys.exit(1)
PY
    ) || { echo "install_profile: could not read $symbol's mark; refusing to install a limit derived at another mark" >&2; return 1; }
  fi
  # The ceiling has one owner, named by the seat env's EXPOSURE_CAP_SOURCE (the shared env is the fallback; `share` is
  # the default, so a host that names nothing keeps the 2026-12-06 model):
  #   share   -- the owner's 2026-12-06 model: ceiling = equity x EXPOSURE_SHARE read at install time, replacing the
  #              profile's max_exposure_usd; the inventory is the smaller of the profile's own limit and the ceiling's
  #              room at the mark -- with no ladder deduction: the ladder's resting clips are inside the inventory
  #              limit, and the engine's own max_exposure check is the overshoot guarantee (check_params still holds
  #              the peak to the ceiling).
  #   profile -- the tracked profile's max_exposure_usd is the declared ceiling and is kept verbatim; the equity is a
  #              feasibility input (stop <= beta*E, sum(ceilings) <= 1.5*E), not a formula for the ceiling, so the
  #              install does not read it. EXPOSURE_SHARE is ignored and named in the line the install prints.
  # The second mode exists because the first silently replaced a declared Chain 1 envelope with a leverage share:
  # 2026-12-21, profile 132.8 installed as 398.01 = 970.76 x 0.41 while the tree's seat share is 0.13416.
  profile_cap=$(python3 - "$READER" "$profile" <<'PY'
import sys
sys.path.insert(0, __import__("os").path.dirname(sys.argv[1]))
import live_config as lc
values = lc.parse(open(sys.argv[2], encoding="utf-8").read(), sys.argv[2])
print(values.get(("engine", "max_exposure_usd"), ""))
PY
)
  [ -n "$profile_cap" ] || { echo "install_profile: $profile names no engine.max_exposure_usd; the ceiling needs one declaration" >&2; return 1; }
  cap_source=$(sed -n 's/^EXPOSURE_CAP_SOURCE=//p' "$(seat_env "$seat")" 2>/dev/null | tail -1)
  [ -n "$cap_source" ] || cap_source=$(sed -n 's/^EXPOSURE_CAP_SOURCE=//p' "$ETC_DIR/live.env" 2>/dev/null | tail -1)
  [ -n "$cap_source" ] || cap_source=share
  case "$cap_source" in
    share|profile) ;;
    *) echo "install_profile: EXPOSURE_CAP_SOURCE='$cap_source' is not share or profile; the seat env names the ceiling's owner" >&2; return 1 ;;
  esac
  # The per-seat share (the owner's 2026-12-06 split): the seat's env names it, the shared file is the fallback, and
  # 0.45 is the single-seat default for a host that has not split yet. In `profile` mode it is named and ignored.
  share=$(sed -n 's/^EXPOSURE_SHARE=//p' "$(seat_env "$seat")" 2>/dev/null | tail -1)
  [ -n "$share" ] || share=$(sed -n 's/^EXPOSURE_SHARE=//p' "$ETC_DIR/live.env" 2>/dev/null | tail -1)
  if [ "$cap_source" = profile ]; then
    # A declared ceiling: keep the profile's value verbatim and read no equity; EXPOSURE_SHARE is reported, not used.
    cap=$profile_cap
  else
    if [ -n "${TOYQUANT_PROFILE_EQUITY:-}" ]; then
      equity=$TOYQUANT_PROFILE_EQUITY
    else
      equity=$(python3 - "$PROBE" "$RUNUSER" "$SERVICE_USER" <<'PY'
import json, subprocess, sys
probe, runner, user = sys.argv[1], sys.argv[2], sys.argv[3]
cmd = ([runner, "-u", user, "--"] if runner else []) + ["python3", probe, "equity"]
try:
    out = subprocess.run(cmd, capture_output=True, text=True, check=True).stdout
    print(json.loads(out.strip().splitlines()[-1])["eq"])
except Exception as error:  # noqa: BLE001 -- the message is the point
    sys.exit(f"install_profile: could not read the account equity: {error}")
PY
      ) || { echo "install_profile: the account equity is unavailable; refusing a limit derived at another equity" >&2; return 1; }
    fi
    [ -n "$share" ] || share=0.45
    cap=$(python3 -c 'import sys; print(round(float(sys.argv[1])*float(sys.argv[2]), 2))' "$equity" "$share") || return 1
  fi
  limit=$(python3 - "$READER" "$profile" "$mark" "$ct_val" "$cap" <<'PY'
import math, sys
sys.path.insert(0, __import__("os").path.dirname(sys.argv[1]))
import live_config as lc
values = lc.parse(open(sys.argv[2], encoding="utf-8").read(), sys.argv[2])
mark, ct_val, cap = float(sys.argv[3]), float(sys.argv[4]), float(sys.argv[5])
profile_inv = float(values.get(("engine", "inventory_limit")) or 0) / (ct_val * 1e6)
if cap <= 0 or mark <= 0 or ct_val <= 0 or profile_inv <= 0:
    sys.exit("the profile names no positive inventory_limit, mark or contract size")
room = cap / (mark * ct_val)
limit = min(profile_inv, math.floor(room))
if limit < 1:
    sys.exit(f"the mark {mark} leaves {room:.2f} contracts of room at a {cap:.2f} USD budget and the profile's inventory is {profile_inv:g}; refusing")
print(int(round(limit * ct_val * 1e6)))
PY
  ) || return 1
  DERIVED=$(mktemp "${TMPDIR:-/tmp}/toyquant-profile.XXXXXX") || { echo "install_profile: could not make a derived-copy file" >&2; return 1; }
  python3 - "$profile" "$DERIVED" "$limit" "$cap" "$seat" <<'PY'
import re, sys
src, dst, limit, cap, seat = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4], sys.argv[5]
text = open(src, encoding="utf-8").read()
# The placeholder lines carry comments; the whole line is replaced, the comment dropped. Measured 2026-12-02: a pattern
# requiring the digits to end the line matched the template zero times and installed the placeholder.
new, count = re.subn(r"(?m)^\s*inventory_limit:\s*\d+[ \t]*(?:#.*)?$", lambda m: "  inventory_limit: " + limit, text)
if count != 1:
    sys.exit(f"{src}: {count} inventory_limit line(s); the derived limit needs exactly one")
new, count = re.subn(r"(?m)^\s*max_exposure_usd:\s*[0-9.]+[ \t]*(?:#.*)?$", lambda m: "  max_exposure_usd: " + cap, new)
if count != 1:
    sys.exit(f"{src}: {count} max_exposure_usd line(s); the derived ceiling needs exactly one")
# The order record is the seat's own file, never the profile's plain prefix: `seat_files.py`'s manifest render overlays it
# the same way, and a profile installed without the overlay has every seat writing `/var/lib/toyquant/live_orders.csv`
# (measured 2026-12-06: the re-opened UP seat wrote the plain file, so the `--seat up` record reader found nothing; the
# 12-03 rows were in `live-up_orders.csv` from an earlier manifest install). Seat 1 is the plain unit's pair.
record = "/var/lib/toyquant/live" if seat == "1" else f"/var/lib/toyquant/live-{seat}"
new, count = re.subn(r"(?m)^\s*record_orders:\s*\S+[ \t]*(?:#.*)?$", lambda m: "  record_orders: " + record, new)
if count != 1:
    sys.exit(f"{src}: {count} record_orders line(s); the seat's record prefix needs exactly one")
open(dst, "w", encoding="utf-8").write(new)
PY
  if [ $? -ne 0 ]; then rm -f "$DERIVED"; DERIVED=""; return 1; fi
  if [ -n "$OWNER_GROUP" ]; then
    chgrp "$OWNER_GROUP" "$DERIVED" && chmod 0640 "$DERIVED" || { rm -f "$DERIVED"; DERIVED=""; return 1; }
  fi
  check "$DERIVED" || { rm -f "$DERIVED"; DERIVED=""; return 1; }
  if [ "$cap_source" = profile ]; then
    echo "install_profile: inventory_limit=$limit max_exposure_usd=$cap derived at mark=$mark (ctVal=$ct_val, source=profile, profile_max_exposure_usd=$profile_cap, share_ignored=${share:-none}, no ladder deduction)"
  else
    echo "install_profile: inventory_limit=$limit max_exposure_usd=$cap derived at mark=$mark (ctVal=$ct_val, equity=$equity, share=$share, source=share, profile_max_exposure_usd=$profile_cap, no ladder deduction)"
  fi
}

apply() {  # apply <seat> <profile>
  local seat=$1 profile=$2 target
  target=$(seat_yaml "$seat")
  [ -f "$profile" ] || { echo "install_profile: $profile is missing" >&2; return 1; }
  check "$profile" || return 1
  derive "$seat" "$profile" || return 1
  if [ -f "$target" ]; then
    cp -p "$target" "$target.bak-profile" || return 1
    echo "install_profile: kept $target.bak-profile"
  fi
  if [ -n "$OWNER_GROUP" ]; then
    /usr/bin/install -m 0640 -g "$OWNER_GROUP" "$DERIVED" "$target" || return 1
  else
    /usr/bin/install -m 0640 "$DERIVED" "$target" || return 1
  fi
  if ! check "$target"; then
    [ -f "$target.bak-profile" ] && cp -p "$target.bak-profile" "$target"
    echo "install_profile: restored $target from its backup" >&2
    return 1
  fi
  echo "install_profile: $target is the profile from $profile"
}

self_test() {
  local scratch status
  scratch=$(mktemp -d)
  cp "$(dirname "$0")/../config/live.example.yaml" "$scratch/good.yaml"
  printf 'engine:\n  symbol: UP-USDT-SWAP\n  not_a_key: 1\n' > "$scratch/bad.yaml"
  # The seat's contract size and a fixed mark: the derivation is exercised without a network, and the expected limit is
  # the owner's formula at 0.3339 with cap 200 and one extra layer's worth of clips on the example's single-contract clip.
  printf 'RELAY_CONTRACT_SIZE=10\n' > "$scratch/live-testseat.env"
  ETC_DIR=$scratch OWNER_GROUP= RUNUSER= READER="$(dirname "$0")/../tools/live/live_config.py" \
    TOYQUANT_PROFILE_EQUITY=500 TOYQUANT_PROFILE_MARK=0.3339 bash "$0" testseat "$scratch/good.yaml" > "$scratch/out.txt" 2>&1
  status=$?
  [ "$status" -eq 0 ] || { echo "self-test: the good profile exited $status" >&2; cat "$scratch/out.txt" >&2; rm -rf "$scratch"; return 1; }
  [ "$(stat -c '%a' "$scratch/live-testseat.yaml")" = "640" ] || { echo "self-test: the installed file is not 0640" >&2; rm -rf "$scratch"; return 1; }
  # The line the log printed must be the line the file carries: the template's placeholder has a trailing comment, and the
  # old pattern silently failed to rewrite it (2026-12-02), so this assertion is the one that would have caught it.
  grep -q 'inventory_limit: 100000000' "$scratch/live-testseat.yaml" || { echo "self-test: the derived limit is not in the installed file" >&2; cat "$scratch/live-testseat.yaml" | head -25 >&2; rm -rf "$scratch"; return 1; }
  grep -q 'inventory_limit: 100000000' "$scratch/good.yaml" || { echo "self-test: the installer rewrote the source profile" >&2; rm -rf "$scratch"; return 1; }
  # The record prefix is the seat's own (2026-12-06): a profile installed without it has every seat writing the plain
  # file, and the `--seat <name>` record reader then finds nothing.
  grep -q 'record_orders: /var/lib/toyquant/live-testseat' "$scratch/live-testseat.yaml" || { echo "self-test: the seat's record prefix did not reach the installed file" >&2; cat "$scratch/live-testseat.yaml" | head -45 >&2; rm -rf "$scratch"; return 1; }
  grep -q 'record_orders: /var/lib/toyquant/live$' "$scratch/good.yaml" || { echo "self-test: the installer rewrote the source profile's record prefix" >&2; rm -rf "$scratch"; return 1; }
  printf 'RELAY_CONTRACT_SIZE=10\nEXPOSURE_SHARE=0.40\n' > "$scratch/live-testseat.env"
  ETC_DIR=$scratch OWNER_GROUP= RUNUSER= READER="$(dirname "$0")/../tools/live/live_config.py" \
    TOYQUANT_PROFILE_EQUITY=500 TOYQUANT_PROFILE_MARK=0.3339 bash "$0" testseat "$scratch/good.yaml" > "$scratch/out40.txt" 2>&1
  [ $? -eq 0 ] || { echo "self-test: the 0.40 share run exited non-zero" >&2; cat "$scratch/out40.txt" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'share=0.40' "$scratch/out40.txt" || { echo "self-test: the seat share was not read" >&2; cat "$scratch/out40.txt" >&2; rm -rf "$scratch"; return 1; }
  printf 'RELAY_CONTRACT_SIZE=10\n' > "$scratch/live-testseat.env"
  grep -q 'inventory_limit=100000000 max_exposure_usd=225.0 derived at mark=0.3339' "$scratch/out.txt" || { echo "self-test: the limit was not derived at the mark" >&2; cat "$scratch/out.txt" >&2; rm -rf "$scratch"; return 1; }
  # A declared ceiling: EXPOSURE_CAP_SOURCE=profile keeps the profile's max_exposure_usd verbatim (200, not 500 x 0.41 =
  # 205), reads no equity (the probe is unreachable here and no TOYQUANT_PROFILE_EQUITY is set) and names the ignored
  # share instead of silently replacing the declaration; the inventory limit still derives at the mark.
  printf 'RELAY_CONTRACT_SIZE=10\nEXPOSURE_SHARE=0.41\nEXPOSURE_CAP_SOURCE=profile\n' > "$scratch/live-testseat.env"
  ETC_DIR=$scratch OWNER_GROUP= RUNUSER= READER="$(dirname "$0")/../tools/live/live_config.py" \
    TOYQUANT_PROFILE_MARK=0.3339 bash "$0" testseat "$scratch/good.yaml" > "$scratch/out_profile.txt" 2>&1
  status=$?
  [ "$status" -eq 0 ] || { echo "self-test: the profile-sourced ceiling run exited $status" >&2; cat "$scratch/out_profile.txt" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'inventory_limit=100000000 max_exposure_usd=200 derived at mark=0.3339' "$scratch/out_profile.txt" || { echo "self-test: the profile's ceiling was not kept" >&2; cat "$scratch/out_profile.txt" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'source=profile' "$scratch/out_profile.txt" || { echo "self-test: the profile ceiling's source was not named" >&2; cat "$scratch/out_profile.txt" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'share_ignored=0.41' "$scratch/out_profile.txt" || { echo "self-test: the ignored share was not named" >&2; cat "$scratch/out_profile.txt" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'equity=' "$scratch/out_profile.txt" && { echo "self-test: the profile-sourced ceiling read the equity" >&2; cat "$scratch/out_profile.txt" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'max_exposure_usd: 200$' "$scratch/live-testseat.yaml" || { echo "self-test: the profile's ceiling did not reach the installed file" >&2; cat "$scratch/live-testseat.yaml" | head -45 >&2; rm -rf "$scratch"; return 1; }
  # The same declaration without EXPOSURE_SHARE: nothing to ignore, same ceiling.
  printf 'RELAY_CONTRACT_SIZE=10\nEXPOSURE_CAP_SOURCE=profile\n' > "$scratch/live-testseat.env"
  ETC_DIR=$scratch OWNER_GROUP= RUNUSER= READER="$(dirname "$0")/../tools/live/live_config.py" \
    TOYQUANT_PROFILE_MARK=0.3339 bash "$0" testseat "$scratch/good.yaml" > "$scratch/out_profile2.txt" 2>&1
  [ $? -eq 0 ] || { echo "self-test: the profile-sourced ceiling without a share exited non-zero" >&2; cat "$scratch/out_profile2.txt" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'max_exposure_usd=200 derived at mark=0.3339' "$scratch/out_profile2.txt" || { echo "self-test: the share-less profile ceiling was not kept" >&2; cat "$scratch/out_profile2.txt" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'share_ignored=none' "$scratch/out_profile2.txt" || { echo "self-test: a share-less profile mode did not say none" >&2; cat "$scratch/out_profile2.txt" >&2; rm -rf "$scratch"; return 1; }
  # An unknown cap source is refused by name and never reaches the target.
  printf 'RELAY_CONTRACT_SIZE=10\nEXPOSURE_CAP_SOURCE=equity\n' > "$scratch/live-testseat.env"
  ETC_DIR=$scratch OWNER_GROUP= RUNUSER= READER="$(dirname "$0")/../tools/live/live_config.py" \
    TOYQUANT_PROFILE_MARK=0.3339 bash "$0" testseat "$scratch/good.yaml" > "$scratch/out_capsrc.txt" 2>&1
  [ $? -ne 0 ] || { echo "self-test: an unknown EXPOSURE_CAP_SOURCE was accepted" >&2; cat "$scratch/out_capsrc.txt" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'EXPOSURE_CAP_SOURCE' "$scratch/out_capsrc.txt" || { echo "self-test: the unknown cap source was not named" >&2; cat "$scratch/out_capsrc.txt" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'max_exposure_usd: 200$' "$scratch/live-testseat.yaml" || { echo "self-test: a refused cap source touched the target" >&2; cat "$scratch/live-testseat.yaml" | head -45 >&2; rm -rf "$scratch"; return 1; }
  # The no-room mark below runs in the default share mode again.
  printf 'RELAY_CONTRACT_SIZE=10\n' > "$scratch/live-testseat.env"
  # Seat 1 is the plain unit's pair: the install must land on `live.yaml`, which `toyquant-live.service` reads, and read
  # the contract size from `live.env` -- never write a `live-1.yaml` that no unit reads.
  cp "$(dirname "$0")/../config/live.example.yaml" "$scratch/seat1.yaml"
  printf 'RELAY_CONTRACT_SIZE=10\n' > "$scratch/live.env"
  ETC_DIR=$scratch OWNER_GROUP= RUNUSER= READER="$(dirname "$0")/../tools/live/live_config.py" \
    TOYQUANT_PROFILE_EQUITY=500 TOYQUANT_PROFILE_MARK=0.3339 bash "$0" 1 "$scratch/seat1.yaml" > "$scratch/out1.txt" 2>&1
  status=$?
  [ "$status" -eq 0 ] || { echo "self-test: the seat-1 profile exited $status" >&2; cat "$scratch/out1.txt" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'inventory_limit=100000000 max_exposure_usd=225.0 derived at mark=0.3339' "$scratch/out1.txt" || { echo "self-test: seat 1's limit was not derived" >&2; cat "$scratch/out1.txt" >&2; rm -rf "$scratch"; return 1; }
  [ "$(stat -c '%a' "$scratch/live.yaml")" = "640" ] || { echo "self-test: seat 1's target is not 0640" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'inventory_limit: 100000000' "$scratch/live.yaml" || { echo "self-test: seat 1's limit did not reach live.yaml" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'record_orders: /var/lib/toyquant/live$' "$scratch/live.yaml" || { echo "self-test: seat 1's record prefix is not the plain file" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'inventory_limit: 100000000' "$scratch/seat1.yaml" || { echo "self-test: seat 1's install rewrote the source profile" >&2; rm -rf "$scratch"; return 1; }
  [ ! -e "$scratch/live-1.yaml" ] || { echo "self-test: seat 1 wrote live-1.yaml, which its unit does not read" >&2; rm -rf "$scratch"; return 1; }
  # A mark with no room for the ladder is refused, and the profile is not installed.
  cp "$(dirname "$0")/../config/live.example.yaml" "$scratch/high.yaml"
  ETC_DIR=$scratch OWNER_GROUP= RUNUSER= READER="$(dirname "$0")/../tools/live/live_config.py" \
    TOYQUANT_PROFILE_EQUITY=500 TOYQUANT_PROFILE_MARK=30 bash "$0" testseat "$scratch/high.yaml" > "$scratch/out3.txt" 2>&1
  [ $? -ne 0 ] || { echo "self-test: a mark with no room was accepted" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'refusing' "$scratch/out3.txt" || { echo "self-test: the no-room refusal was not named" >&2; rm -rf "$scratch"; return 1; }
  ETC_DIR=$scratch OWNER_GROUP= RUNUSER= READER="$(dirname "$0")/../tools/live/live_config.py" \
    TOYQUANT_PROFILE_EQUITY=500 TOYQUANT_PROFILE_MARK=0.3339 bash "$0" testseat "$scratch/bad.yaml" > "$scratch/out2.txt" 2>&1
  [ $? -ne 0 ] || { echo "self-test: the bad profile exited 0" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'refused' "$scratch/out2.txt" || { echo "self-test: the bad profile was not refused by name" >&2; rm -rf "$scratch"; return 1; }
  # The file the unit reads must still be the good one after the refusal restored it.
  grep -q 'not_a_key' "$scratch/live-testseat.yaml" && { echo "self-test: the refused profile reached the target" >&2; rm -rf "$scratch"; return 1; }
  rm -rf "$scratch"
  echo "install_profile self-test OK (the limit derived at the mark, the seat record prefix overlaid, 0640 installed, seat 1 lands on live.yaml, a declared profile ceiling kept with its ignored share, an unknown cap source refused, a no-room mark refused, a bad profile refused and the target restored)"
}

if [ "${1:-}" = "--self-test" ]; then self_test; exit $?; fi
seat=${1:-}
profile=${2:-}
[ -n "$seat" ] && [ -n "$profile" ] || { echo "install_profile: name a seat and a profile (or --self-test)" >&2; exit 2; }
case "$seat" in *[!a-z0-9]*) echo "install_profile: '$seat' is not a seat name" >&2; exit 2 ;; esac
apply "$seat" "$profile"
