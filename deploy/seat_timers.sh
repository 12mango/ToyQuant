#!/usr/bin/env bash
# Which windows will open, and with which switch. Read-only: it lists the timers and their OnCalendar lines, the
# seats' env switches with the credential masks, and the relays' recent login answers. The 2026-12-01 evening asked
# "NES opened an extra window today" -- a timer double-fire and a quoted RELAY_ORDER_LIVE are both answered here.
#
# **The seats are read from what is installed, never a list beside it.** The list named `up` and `nes` on 2026-12-06
# while the DNA seat was armed and its 15:00 window timer had already fired: the read answered for two seats and the
# third was invisible, so a reader could not see whether its stop timer was enabled. Seat 1 is `/etc/toyquant/live.env`
# (the shared file); every `/etc/toyquant/live-<seat>.env` is one more seat, whichever the tree adds next.
set -u

env_file() {  # env_file <path>: the switch lines, with the credentials masked and never printed
  local file=$1 name value
  echo "-- $file"
  if [ ! -f "$file" ]; then echo "   absent"; return 0; fi
  grep -E '^[[:space:]]*(export[[:space:]]+)?RELAY_(ORDER_VENUE|ORDER_REST|ORDER_LIVE|INSTRUMENT)=' "$file" | sed 's/^/   /'
  for name in TOYQUANT_API_KEY TOYQUANT_API_SECRET TOYQUANT_PASSPHRASE; do
    value=$(sed -n "s/^[[:space:]]*\(export[[:space:]]\{1,\}\)\{0,1\}${name}=//p" "$file" | tail -1 | tr -d '"'"'"' ')
    if [ -n "$value" ]; then echo "   ${name}=set(len=${#value}, ..${value: -4})"; else echo "   ${name}=absent"; fi
  done
}

seats=()
for file in /etc/toyquant/live-*.env; do
  [ -f "$file" ] || continue
  seat=${file##*/}; seat=${seat#live-}; seat=${seat%.env}
  seats+=("$seat")
done

echo "== timers"
systemctl list-timers --all --no-pager 'toyquant*' 2>/dev/null | head -20

echo "== window-start units"
for seat in "${seats[@]}"; do
  for kind in start stop; do
    unit="toyquant-window-$kind@$seat.timer"
    echo "-- $unit"
    if systemctl cat "$unit" >/dev/null 2>&1; then
      systemctl cat "$unit" 2>/dev/null | grep -E 'OnCalendar|Persistent|Unit=' | sed 's/^/   /'
      systemctl show "$unit" -p ActiveState -p UnitFileState -p NextElapseUSecRealtime 2>/dev/null | sed 's/^/   /'
    else
      echo "   absent"
    fi
  done
done

echo "== env switches"
env_file /etc/toyquant/live.env
for seat in "${seats[@]}"; do
  env_file "/etc/toyquant/live-$seat.env"
done

echo "== relay logins (last 3 hours)"
for seat in "${seats[@]}"; do
  unit="toyquant-relay@$seat"
  echo "-- $unit"
  journalctl -u "$unit" --since '-3 hours' --no-pager 2>/dev/null | grep -iE 'login|logon|401|error|auth' | tail -3 | sed 's/^/   /' || true
done
exit 0
