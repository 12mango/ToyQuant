#!/usr/bin/env bash
# Which windows will open, and with which switch. Read-only: it lists the timers and their OnCalendar lines, the
# seats' env switches with the credential masks, and the relays' recent login answers. The 2026-12-01 evening asked
# "NES opened an extra window today" -- a timer double-fire and a quoted RELAY_ORDER_LIVE are both answered here.
set -u

echo "== timers"
systemctl list-timers --all --no-pager 'toyquant*' 2>/dev/null | head -20

echo "== window-start units"
for unit in toyquant-window-start@up.timer toyquant-window-start@nes.timer toyquant-window-stop@up.timer toyquant-window-stop@nes.timer; do
  echo "-- $unit"
  if systemctl cat "$unit" >/dev/null 2>&1; then
    systemctl cat "$unit" 2>/dev/null | grep -E 'OnCalendar|Persistent|Unit=' | sed 's/^/   /'
    systemctl show "$unit" -p ActiveState -p UnitFileState -p NextElapseUSecRealtime 2>/dev/null | sed 's/^/   /'
  else
    echo "   absent"
  fi
done

echo "== env switches"
for f in /etc/toyquant/live.env /etc/toyquant/live-up.env /etc/toyquant/live-nes.env; do
  echo "-- $f"
  if [ ! -f "$f" ]; then echo "   absent"; continue; fi
  grep -E '^[[:space:]]*(export[[:space:]]+)?RELAY_(ORDER_VENUE|ORDER_REST|ORDER_LIVE|INSTRUMENT)=' "$f" | sed 's/^/   /'
  for name in TOYQUANT_API_KEY TOYQUANT_API_SECRET TOYQUANT_PASSPHRASE; do
    value=$(sed -n "s/^[[:space:]]*\(export[[:space:]]\{1,\}\)\{0,1\}${name}=//p" "$f" | tail -1 | tr -d '"'"'"' ')
    if [ -n "$value" ]; then echo "   ${name}=set(len=${#value}, ..${value: -4})"; else echo "   ${name}=absent"; fi
  done
done

echo "== relay logins (last 3 hours)"
for unit in toyquant-relay@up toyquant-relay@nes; do
  echo "-- $unit"
  journalctl -u "$unit" --since '-3 hours' --no-pager 2>/dev/null | grep -iE 'login|logon|401|error|auth' | tail -3 | sed 's/^/   /' || true
done
exit 0
