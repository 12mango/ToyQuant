#!/usr/bin/env bash
# One seat's config, written from a profile the tree carries: the file the unit reads is the profile, validated by the
# same reader the unit's ExecStartPre runs, and the file it replaces is kept as `<name>.bak-profile`.
#
#   sudo bash /opt/toyquant/deploy/install_profile.sh nes /tmp/toyquant-profile.yaml
#   bash deploy/install_profile.sh --self-test
#
# Why it is not `--ops seat`: that writer renders a seat from the template and a spec (instrument, ports, ceiling). A
# profile is the whole file -- the window clocks, the halt, the layers -- and the only thing that should change between
# a profile and the running seat is which file the unit reads.
set -u

ETC_DIR=${ETC_DIR:-/etc/toyquant}
SERVICE_USER=${SERVICE_USER:-toyquant}
OWNER_GROUP=${OWNER_GROUP-$SERVICE_USER}
READER=${READER:-/opt/toyquant/tools/live/live_config.py}
RUNUSER=${RUNUSER-runuser}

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

apply() {  # apply <seat> <profile>
  local seat=$1 profile=$2 target
  target="$ETC_DIR/live-$seat.yaml"
  [ -f "$profile" ] || { echo "install_profile: $profile is missing" >&2; return 1; }
  check "$profile" || return 1
  if [ -f "$target" ]; then
    cp -p "$target" "$target.bak-profile" || return 1
    echo "install_profile: kept $target.bak-profile"
  fi
  if [ -n "$OWNER_GROUP" ]; then
    /usr/bin/install -m 0640 -g "$OWNER_GROUP" "$profile" "$target" || return 1
  else
    /usr/bin/install -m 0640 "$profile" "$target" || return 1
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
  ETC_DIR=$scratch OWNER_GROUP= RUNUSER= READER="$(dirname "$0")/../tools/live/live_config.py" \
    bash "$0" testseat "$scratch/good.yaml" > "$scratch/out.txt" 2>&1
  status=$?
  [ "$status" -eq 0 ] || { echo "self-test: the good profile exited $status" >&2; cat "$scratch/out.txt" >&2; rm -rf "$scratch"; return 1; }
  [ "$(stat -c '%a' "$scratch/live-testseat.yaml")" = "640" ] || { echo "self-test: the installed file is not 0640" >&2; rm -rf "$scratch"; return 1; }
  ETC_DIR=$scratch OWNER_GROUP= RUNUSER= READER="$(dirname "$0")/../tools/live/live_config.py" \
    bash "$0" testseat "$scratch/bad.yaml" > "$scratch/out2.txt" 2>&1
  [ $? -ne 0 ] || { echo "self-test: the bad profile exited 0" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'refused' "$scratch/out2.txt" || { echo "self-test: the bad profile was not refused by name" >&2; rm -rf "$scratch"; return 1; }
  # The file the unit reads must still be the good one after the refusal restored it.
  grep -q 'not_a_key' "$scratch/live-testseat.yaml" && { echo "self-test: the refused profile reached the target" >&2; rm -rf "$scratch"; return 1; }
  rm -rf "$scratch"
  echo "install_profile self-test OK (a good profile installed 0640, a bad one refused and the target restored)"
}

if [ "${1:-}" = "--self-test" ]; then self_test; exit $?; fi
seat=${1:-}
profile=${2:-}
[ -n "$seat" ] && [ -n "$profile" ] || { echo "install_profile: name a seat and a profile (or --self-test)" >&2; exit 2; }
case "$seat" in *[!a-z0-9]*) echo "install_profile: '$seat' is not a seat name" >&2; exit 2 ;; esac
apply "$seat" "$profile"
