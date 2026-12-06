#!/usr/bin/env bash
# Make a fresh host able to run a session, and make a running host agree with this file again. Idempotent: every step is
# a create-if-absent or an install, so the second run of this script is a no-op with a report.
#
#   sudo bash deploy/bootstrap_server.sh                 # do the work
#   sudo bash deploy/bootstrap_server.sh --dry-run       # print what it would do
#
# What it does *not* do: it never writes a credential and never writes a live configuration. Those are the operator's two
# files (`/etc/toyquant/live.env` and `/etc/toyquant/live.yaml`), they are created from the tracked templates with
# `install -m 0640` and edited in place, and this script refuses to start a session without them.
#
# The script is written for Ubuntu 24.04 (the host the deploy names) and checks for `apt-get` and `systemctl` rather than
# assuming them, because a bootstrap that half-runs on the wrong distribution is worse than one that refuses.
set -euo pipefail

REPO_DIR=/opt/toyquant
ETC_DIR=/etc/toyquant
SERVICE_USER=toyquant
SERVICE_NAME=toyquant-live
DRY_RUN=0

while [ $# -gt 0 ]; do
  case "$1" in
    --repo-dir) REPO_DIR=$2; shift 2 ;;
    --etc-dir) ETC_DIR=$2; shift 2 ;;
    --user) SERVICE_USER=$2; shift 2 ;;
    --dry-run) DRY_RUN=1; shift ;;
    -h|--help) sed -n '2,16p' "$0"; exit 0 ;;
    *) echo "bootstrap: unknown argument $1" >&2; exit 2 ;;
  esac
done

run() {  # run <description> <command...>
  local what=$1
  shift
  if [ "$DRY_RUN" = 1 ]; then
    echo "would: $what"
    return 0
  fi
  echo "doing: $what"
  "$@"
}

[ "$(id -u)" = 0 ] || [ "$DRY_RUN" = 1 ] || { echo "bootstrap: needs root (or --dry-run)" >&2; exit 2; }
command -v systemctl > /dev/null || { echo "bootstrap: no systemctl; this is not a systemd host" >&2; exit 2; }
[ -d "$REPO_DIR" ] || { echo "bootstrap: $REPO_DIR does not exist -- unpack the deploy bundle there first" >&2; exit 2; }

# The packages a session needs: the interpreter the relay and the config reader run on, the CA store a TLS call needs,
# and the log rotator that keeps a week of journal-adjacent files from filling the disk.
if command -v apt-get > /dev/null; then
  run "install the runtime packages" apt-get install -y --no-install-recommends python3 ca-certificates logrotate
else
  echo "bootstrap: no apt-get; install python3, ca-certificates and logrotate yourself" >&2
fi

# An unprivileged service account. A session that runs as root turns a bug in the quote loop into a bug in the host.
if ! id "$SERVICE_USER" > /dev/null 2>&1; then
  run "create the service account $SERVICE_USER" \
    useradd --system --create-home --home-dir "/var/lib/$SERVICE_USER" --shell /usr/sbin/nologin "$SERVICE_USER"
fi

# The two directories have different lives: the program is replaced by every deploy, the configuration outlives them.
run "create the program directory" install -d -m 0755 "$REPO_DIR"
for sub in data/runtime logs config deploy; do
  run "create $REPO_DIR/$sub" install -d -m 0755 "$REPO_DIR/$sub"
done
run "create the configuration directory" install -d -m 0750 -g "$SERVICE_USER" "$ETC_DIR"
# The account that reads the session's journal has to be in the journal's group, and the unit grants it with
# `SupplementaryGroups=systemd-journal` -- which covers the timer and nothing else. A one-off run of the same report from
# the ops menu inherits no supplementary group, so the account itself is a member: measured 2026-11-27, a backfill run
# without it reported "no [PORTFOLIO] line in the window" and wrote a `sessions=0` row about a session whose numbers were
# in the journal, `sg` asked for the group's password (`Invalid password`), and `sudo -g` was refused by this host's
# NOPASSWD rules (`sudo: a password is required`). `usermod -aG` is idempotent.
run "add $SERVICE_USER to the journal's group" usermod -aG systemd-journal "$SERVICE_USER"
run "hand the writable paths to $SERVICE_USER" chown -R "$SERVICE_USER:$SERVICE_USER" \
  "$REPO_DIR/data/runtime" "$REPO_DIR/logs"

# Rotation, so that a session left running for a month does not fill the disk with its own log.
if [ -f "$REPO_DIR/deploy/logrotate/toyquant" ]; then
  run "install the logrotate rule" install -m 0644 "$REPO_DIR/deploy/logrotate/toyquant" /etc/logrotate.d/toyquant
else
  echo "bootstrap: $REPO_DIR/deploy/logrotate/toyquant is missing from the bundle" >&2
fi
# The journal's own ceiling. logrotate bounds the engine's files and nothing bounded systemd's journal, which is the log a
# 20 GB disk loses to first -- and the drop-in is what makes it 500 MB rather than the distribution's 10% of the volume.
if [ -f "$REPO_DIR/deploy/journald/toyquant.conf" ]; then
  run "create the journald drop-in directory" install -d -m 0755 /etc/systemd/journald.conf.d
  run "install the journald ceiling" install -m 0644 "$REPO_DIR/deploy/journald/toyquant.conf" \
    /etc/systemd/journald.conf.d/toyquant.conf
  run "reload journald" systemctl restart systemd-journald
else
  echo "bootstrap: $REPO_DIR/deploy/journald/toyquant.conf is missing from the bundle" >&2
fi

# The units are installed here rather than by the workflow so that a host brought up by hand and a host brought up by CI
# end up identical. Two of them: the relay talks to the venue and holds the only key, the engine reads its sockets.
SERVICE_NAME=${SERVICE_NAME:-toyquant-live}
RELAY_SERVICE_NAME=${RELAY_SERVICE_NAME:-toyquant-relay}
units=""
# The notifier is a template unit (`name@.service`), so it is installed under the name it is instantiated from and never
# enabled: `OnFailure=` in the two units above is its only caller. The plain relay, session and window-stop oneshot were
# seat 1 and are retired by the fold -- the seats are the `@`-units, enabled per `/etc/toyquant/seats` below -- so the
# plain pair is no longer installed and can never be re-enabled by a later deploy (which would undo `fold_finish`).
for unit in toyquant-notify@ toyquant-report toyquant-guard; do
  if [ -f "$REPO_DIR/deploy/$unit.service" ]; then
    run "install $unit" install -m 0644 "$REPO_DIR/deploy/$unit.service" "/etc/systemd/system/$unit.service"
    units="$units $unit"
  else
    echo "bootstrap: $REPO_DIR/deploy/$unit.service is missing from the bundle" >&2
  fi
done
# The **seat templates**: a second instrument's relay, session, and window pair, installed whether or not a second seat
# exists, because a file that only arrives with the seat is a file whose first run is the seat's first run. They are
# `@`-units and so are never enabled here; `/etc/toyquant/seats` is the list the block below this one reads.
#
# Three `.service` and two `.timer`, and the split matters: `toyquant-window-stop@` carries **both** -- a timer that fires a
# oneshot -- and installing only the timer makes systemd refuse to start it with "Refusing to start, unit
# toyquant-window-stop@<seat>.service to trigger not loaded" (measured 2026-11-29, the deploy that switched the seat on).
for unit in toyquant-relay@ toyquant-live@ toyquant-window-stop@; do
  if [ -f "$REPO_DIR/deploy/$unit.service" ]; then
    run "install $unit.service" install -m 0644 "$REPO_DIR/deploy/$unit.service" "/etc/systemd/system/$unit.service"
    units="$units $unit"
  else
    echo "bootstrap: $REPO_DIR/deploy/$unit.service is missing from the bundle" >&2
  fi
done
for unit in toyquant-window-start@ toyquant-window-stop@; do
  if [ -f "$REPO_DIR/deploy/$unit.timer" ]; then
    run "install $unit.timer" install -m 0644 "$REPO_DIR/deploy/$unit.timer" "/etc/systemd/system/$unit.timer"
    units="$units $unit"
  else
    echo "bootstrap: $REPO_DIR/deploy/$unit.timer is missing from the bundle" >&2
  fi
done
# `wait_for_seat_ports.sh` is called by the templated unit. The bundle already puts it beside the units
# (`deploy.yml`'s package step installs it 0755 into the tree), so this only checks it is there: an `install` from
# `$REPO_DIR/deploy/` to `/opt/toyquant/deploy/` is the same file onto itself, which `install` refuses -- measured
# 2026-11-29, and the refusal took the whole deploy down before systemd was touched.
if [ ! -f "$REPO_DIR/deploy/wait_for_seat_ports.sh" ]; then
  echo "bootstrap: deploy/wait_for_seat_ports.sh is missing from the bundle; a second seat's engine cannot wait for its ports" >&2
fi
if [ -n "$units" ]; then
  run "reload systemd" systemctl daemon-reload
  # A unit file written a moment before `daemon-reload` can be missed by the reload's scan, and the failure is confusing
  # rather than silent: measured 2026-11-27, `systemctl enable toyquant-relay` accepted the name while the next
  # `systemctl restart toyquant-relay` answered `Unit toyquant-relay.service not found`, and the same query six minutes
  # later reported `LoadState=loaded` with the file this script had installed. So the reload is asked, with a bound, to
  # account for every unit it was just handed; a host that never does fails here, naming the unit, instead of in the
  # deploy's third systemctl call.
  unknown=""
  for _ in $(seq 1 20); do
    unknown=""
    for unit in $units; do
      # A template unit (`name@.service`) has no `LoadState` of its own -- systemd resolves the name to an instance, and
      # nothing starts this one but `OnFailure=` -- so the question is asked of the units that are startable.
      case "$unit" in
        *@) continue ;;
      esac
      state=$(systemctl show -p LoadState --value "$unit" 2>/dev/null || true)
      case "$state" in
        loaded|masked) : ;;  # masked is an operator's decision and is still a unit the manager knows
        *) unknown="$unknown $unit" ;;
      esac
    done
    if [ -z "$unknown" ]; then
      break
    fi
    sleep 0.5
    systemctl daemon-reload
  done
  if [ -n "$unknown" ]; then
    echo "bootstrap: systemd did not load$unknown after daemon-reload: the unit files are installed but the manager" \
      "cannot see them (run systemctl daemon-reload, then systemctl status <unit>)" >&2
    exit 1
  fi
  echo "bootstrap: systemd loaded$units"
  for unit in $units; do
    case "$unit" in
      *@) : ;;  # a template is not enabled: nothing starts it but `OnFailure=`
      *)
        # Only a unit with an `[Install]` section can be enabled, and systemd answers the others with a four-line
        # explanation that reads like an error in a deploy log ("The unit files have no installation config..."). The
        # report unit is the timer's, so it is started by `toyquant-report.timer` and never enabled itself.
        if grep -q '^\[Install\]' "/etc/systemd/system/$unit.service"; then
          run "enable $unit at boot" systemctl enable "$unit"
        else
          echo "bootstrap: $unit has no [Install] section; something else starts it (a timer or a unit), so it is not enabled"
        fi ;;
    esac
  done
fi

# **The second seat.** `/etc/toyquant/seats` is one seat name per line -- the operator's file, ignored by nothing but the
# host -- and each name turns into three enabled units and two required config files:
#
#   live-<seat>.yaml   the engine's config, `live_config.py --flags` reads it   (the seat's instrument and knobs)
#   live-<seat>.env    the relay's seat facts: instrument, tick, contract size, the two ports (credentials stay in `live.env`)
#   toyquant-relay@<seat>.service, toyquant-live@<seat>.service,
#   toyquant-window-start@<seat>.timer, toyquant-window-stop@<seat>.timer
#
# The order is the defect this block exists to prevent: `enable` before the files exist is a unit that starts at 13:30 and
# exits 1 into a restart loop five times, which reads in the journal like a venue fault. So the files are checked first and
# a missing one is named and fatal; a seat listed twice is refused; and the *timers* are enabled rather than the session,
# so a bootstrap run in the middle of the day does not open a position outside the window.
SEATS_FILE=/etc/toyquant/seats
if [ -f "$SEATS_FILE" ]; then
  seats=$(sed -e 's/#.*//' -e 's/[[:space:]]//g' "$SEATS_FILE" | grep -v '^$' || true)
  dupes=$(printf '%s\n' "$seats" | sort | uniq -d)
  if [ -n "$dupes" ]; then
    echo "bootstrap: $SEATS_FILE names the same seat twice: $(printf '%s' "$dupes" | tr '\n' ' ')" >&2
    exit 1
  fi
  for seat in $seats; do
    case "$seat" in
      *[!a-z0-9]*) echo "bootstrap: seat '$seat' in $SEATS_FILE must be lower-case letters and digits (it becomes a unit name)" >&2; exit 1 ;;
    esac
    missing=""
    [ -f "/etc/toyquant/live-$seat.yaml" ] || missing="$missing /etc/toyquant/live-$seat.yaml"
    [ -f "/etc/toyquant/live-$seat.env" ] || missing="$missing /etc/toyquant/live-$seat.env"
    if [ -n "$missing" ]; then
      echo "bootstrap: seat '$seat' is named in $SEATS_FILE and is missing$missing" >&2
      echo "bootstrap: the seat is not enabled; write both files (the templates are deploy/live-seat.env.example and" >&2
      echo "bootstrap: config/live.example.yaml) and re-run the deploy" >&2
      exit 1
    fi
    # The venue trio may live in the seat's own env: the units load `live-<seat>.env` **after** `live.env`, so a later
    # file wins on a name both set, and that is how a production seat and a demo seat share one host (2026-12-01: the
    # shared file was the only order-venue layer, so enabling one seat live would have flipped every other seat). What
    # is refused is a *half-named* override: a seat that names RELAY_ORDER_LIVE=1 must name its own venue and REST in
    # the same file, because the shared file may be the other venue's and it is the later file that wins.
    seat_live=$(sed -n 's/^[[:space:]]*\(export[[:space:]]\{1,\}\)\{0,1\}RELAY_ORDER_LIVE=//p' "/etc/toyquant/live-$seat.env" | tail -1)
    if [ -n "$seat_live" ]; then
      case "$seat_live" in
        0|1) ;;
        *) echo "bootstrap: /etc/toyquant/live-$seat.env names RELAY_ORDER_LIVE=$seat_live; it is 0 or 1" >&2; exit 1 ;;
      esac
      if [ "$seat_live" = "1" ]; then
        for key in RELAY_ORDER_VENUE RELAY_ORDER_REST; do
          if ! grep -qE "^[[:space:]]*(export[[:space:]]+)?$key=" "/etc/toyquant/live-$seat.env"; then
            echo "bootstrap: /etc/toyquant/live-$seat.env names RELAY_ORDER_LIVE=1 and not $key; a live seat names its" >&2
            echo "bootstrap: own venue and REST in the same file (the shared file may be the other venue's)" >&2
            exit 1
          fi
        done
      fi
    fi
    # The engine's own reader refuses a bad file before systemd ever starts it, and its message is the one a reader wants.
    cfg=$(python3 "$REPO_DIR/tools/live/live_config.py" --flags "/etc/toyquant/live-$seat.yaml" 2>&1) || {
      echo "bootstrap: live_config.py refused /etc/toyquant/live-$seat.yaml for seat '$seat':" >&2
      printf '%s\n' "$cfg" >&2
      exit 1
    }
    # The engine's symbol must be the instrument the relay was told to serve, or the seat quotes one book and orders
    # another -- the mixed-venue defect the live page names, in its seat form.
    symbol=$(printf '%s\n' "$cfg" | awk '{for (i = 1; i <= NF; i++) if ($i ~ /-USDT-SWAP$|-USD-SWAP$/) { print $i; exit }}')
    relay_instrument=$(sed -n 's/^RELAY_INSTRUMENT=//p' "/etc/toyquant/live-$seat.env" | tail -1)
    if [ -n "$symbol" ] && [ -n "$relay_instrument" ] && [ "$symbol" != "$relay_instrument" ]; then
      echo "bootstrap: seat '$seat' asks the engine for '$symbol' while its relay serves '$relay_instrument'" >&2
      exit 1
    fi
    # The seat's own wiring, by the same script the unit's ExecCondition runs: the floors file this deploy just
    # installed, an order instrument code that belongs to this instrument, and a symbol the relay serves. An
    # inconsistency is fatal -- a green deploy that enables a seat which then trades the wrong instrument is the
    # 2026-12-06 DNA failure, and it cost a window.
    if [ -x "$REPO_DIR/deploy/seat_ready.py" ]; then
      ready_out=$(python3 "$REPO_DIR/deploy/seat_ready.py" --seat "$seat" --etc-dir "$ETC_DIR" --repo-dir "$REPO_DIR" 2>&1)
      ready_rc=$?
      case "$ready_rc" in
        0) echo "bootstrap: seat '$seat' is ready (floors row, instrument, order instrument code)" ;;
        255) echo "bootstrap: seat '$seat' is inconsistent; fixing it is the operator's, and enabling it now would" >&2
             echo "bootstrap: open a window that trades the wrong instrument or fails its gate:" >&2
             printf '%s\n' "$ready_out" >&2
             exit 1 ;;
        *) echo "bootstrap: seat '$seat' could not be fully verified (the window's own check will decide): $ready_out" >&2 ;;
      esac
    fi
    for unit in "toyquant-relay@$seat.service" "toyquant-live@$seat.service"; do
      run "enable $unit at boot" systemctl enable "$unit"
      state=$(systemctl show -p LoadState --value "$unit" 2>/dev/null || true)
      case "$state" in
        loaded) : ;;
        *) echo "bootstrap: $unit did not load (LoadState='$state')" >&2; exit 1 ;;
      esac
    done
    # The **timers** are started as well as enabled, and that difference is tonight's whole question: `enable` schedules an
    # elapse at the next boot, so a seat switched on at 06:00 would first fire after a reboot -- `systemctl list-timers`
    # showing `NEXT = -` beside a unit that is loaded and enabled, which is what this line was written from (measured
    # 2026-11-29). Starting a timer opens no position; it is the session the timer would start that must wait for 13:30.
    # A seat's own hours, when its env file names two. The template carries one clock for every seat, so a seat that
    # must trade elsewhere gets a systemd drop-in written from its own file rather than a second template to keep in
    # step. It is written before the timers are started below, because `enable --now` reads what is on disk.
    seat_start=$(sed -n 's/^WINDOW_START=//p' "/etc/toyquant/live-$seat.env" | tail -1)
    seat_stop=$(sed -n 's/^WINDOW_STOP=//p' "/etc/toyquant/live-$seat.env" | tail -1)
    if [ -n "$seat_start" ] || [ -n "$seat_stop" ]; then
      for pair in "start:$seat_start" "stop:$seat_stop"; do
        kind=${pair%%:*}
        when=${pair#*:}
        [ -n "$when" ] || continue
        # A comma list opens more than one window on purpose: the UP seat runs 09:00 and 12:30 UTC from 2026-12-06 (two
        # windows, one instrument, one session config). Each clock is validated on its own, so a typo names the entry.
        IFS=',' read -r -a clocks <<< "$when"
        lines=""
        for clock in "${clocks[@]}"; do
          case "$clock" in
            [0-2][0-9]:[0-5][0-9]) : ;;
            *) echo "bootstrap: seat '$seat' names WINDOW_${kind^^}=$when, which is not a comma list of HH:MM" >&2; exit 1 ;;
          esac
          lines+="OnCalendar=*-*-* $clock:00 UTC"$'\n'
        done
        dir="/etc/systemd/system/toyquant-window-$kind@$seat.timer.d"
        run "seat $seat: $kind window at $when UTC" install -d "$dir"
        # The empty `OnCalendar=` first is the reset: a drop-in that only names a new clock *adds* a second one to the
        # template's, and on 2026-12-01 the NES seat fired at both 12:30 (the template's) and 01:30 (its own) -- two
        # windows in one day for a seat that must have one. The reset is what makes "a seat's own hours" true; a comma
        # list then opens two windows deliberately.
        printf '[Timer]\nOnCalendar=\n%s' "$lines" \
          | run "seat $seat: $kind drop-in" tee "$dir/10-seat-window.conf" >/dev/null
      done
      run "reload after seat $seat's window" systemctl daemon-reload
    fi
    for unit in "toyquant-window-start@$seat.timer" "toyquant-window-stop@$seat.timer"; do
      run "enable --now $unit" systemctl enable --now "$unit"
      state=$(systemctl show -p LoadState --value "$unit" 2>/dev/null || true)
      case "$state" in
        loaded) : ;;
        *) echo "bootstrap: $unit did not load (LoadState='$state')" >&2; exit 1 ;;
      esac
      active=$(systemctl is-active "$unit" 2>/dev/null || true)
      # A timer reports `active (waiting)`, and asking immediately after `enable --now` can read `inactive` for a moment --
      # measured 2026-11-29: the start timer was accepted and the stop timer read `inactive` in the same loop, and the
      # deploy went red on it. So it is waited for, bounded, and the unit's own status is printed when it never arrives.
      waited=0
      while [ "$active" != "active" ] && [ "$waited" -lt 10 ]; do
        sleep 1
        waited=$((waited + 1))
        active=$(systemctl is-active "$unit" 2>/dev/null || true)
      done
      if [ "$active" != "active" ]; then
        echo "bootstrap: $unit is '$active' ${waited}s after enable --now; it would not fire:" >&2
        systemctl status "$unit" --no-pager -l 2>&1 | head -12 >&2 || true
        exit 1
      fi
    done
    echo "bootstrap: seat '$seat' enabled -- $relay_instrument, session on the 13:30-15:32 UTC clock"
  done
else
  echo "bootstrap: no $SEATS_FILE; the host runs seat 1 only (that is the default, not a fault)"
fi
# The daily report is a timer, not a unit: enabled and started, so `systemctl list-timers` can answer "when is the next
# one" and `journalctl -u toyquant-report` answers "what did the last one say".
if [ -f "$REPO_DIR/deploy/toyquant-report.timer" ]; then
  run "install the daily report timer" install -m 0644 "$REPO_DIR/deploy/toyquant-report.timer" \
    /etc/systemd/system/toyquant-report.timer
  run "start the daily report timer" systemctl enable --now toyquant-report.timer
  # The **restart** is what makes a rewritten OnCalendar take effect: `enable --now` on an already-active timer is a
  # no-op, and a timer keeps the elapse it was armed with (measured 2026-12-01 on the seat timers, and the same reload
  # question). The report now fires after each possible window close (12:05, 15:35, 18:05), so the file and the armed
  # elapse must agree or a window's mail is silently not scheduled.
  run "reload the daily report timer" systemctl restart toyquant-report.timer
else
  echo "bootstrap: $REPO_DIR/deploy/toyquant-report.timer is missing from the bundle" >&2
fi
# The rejection guard: a timer, ten minutes between ticks, reading only a live seat's order record. Same restart
# question as the report timer -- `enable --now` on an active timer keeps its old elapse.
if [ -f "$REPO_DIR/deploy/toyquant-guard.timer" ]; then
  run "install the rejection guard timer" install -m 0644 "$REPO_DIR/deploy/toyquant-guard.timer" \
    /etc/systemd/system/toyquant-guard.timer
  run "start the rejection guard timer" systemctl enable --now toyquant-guard.timer
  run "reload the rejection guard timer" systemctl restart toyquant-guard.timer
else
  echo "bootstrap: $REPO_DIR/deploy/toyquant-guard.timer is missing from the bundle" >&2
fi

# The calendar's dynamic layer, on a daily timer: the venue's own scheduled maintenance is the one event that changes at
# short notice, so it is fetched rather than written down. The directory is the gate's second input -- 0750 root:toyquant
# like `/etc/toyquant` itself, so the unit (root) writes into it and the engine (toyquant) reads it -- and the timer is
# named by hand for the same reason the window timers are: a loop that appends `.service` cannot install a `.timer`.
run "create $ETC_DIR/calendar.d" install -d -m 0750 -g "$SERVICE_USER" "$ETC_DIR/calendar.d"
if [ -f "$REPO_DIR/deploy/toyquant-calendar.service" ] && [ -f "$REPO_DIR/deploy/toyquant-calendar.timer" ]; then
  run "install toyquant-calendar.service" install -m 0644 "$REPO_DIR/deploy/toyquant-calendar.service" \
    /etc/systemd/system/toyquant-calendar.service
  run "install toyquant-calendar.timer" install -m 0644 "$REPO_DIR/deploy/toyquant-calendar.timer" \
    /etc/systemd/system/toyquant-calendar.timer
  units="$units toyquant-calendar"
  run "arm the calendar timer" systemctl enable --now toyquant-calendar.timer
else
  echo "bootstrap: the calendar unit or timer is missing from the bundle; the gate reads only the operator's dates" >&2
fi

# The two operator files. This script creates them *from the templates* when they are absent, so that the first deploy
# has something to read, and refuses to touch them afterwards: a rewrite of a live configuration is an action a person
# takes, not one a bootstrap repeats.
if [ ! -f "$ETC_DIR/live.yaml" ]; then
  if [ -f "$REPO_DIR/config/live.example.yaml" ]; then
    run "seed $ETC_DIR/live.yaml from the template" install -m 0640 -g "$SERVICE_USER" \
      "$REPO_DIR/config/live.example.yaml" "$ETC_DIR/live.yaml"
    echo "bootstrap: $ETC_DIR/live.yaml is the template -- edit it before the first real session"
  fi
fi
if [ ! -f "$ETC_DIR/live.env" ]; then
  if [ -f "$REPO_DIR/.env.example" ]; then
    run "seed $ETC_DIR/live.env from the template" install -m 0640 -g "$SERVICE_USER" \
      "$REPO_DIR/.env.example" "$ETC_DIR/live.env"
    echo "bootstrap: $ETC_DIR/live.env carries placeholders -- fill them in before the first real session"
  fi
fi
# Notifications are optional, and seeding the template is what makes the notifier's first failure a mail rather than a
# journal line about a missing file. Created like the other two and never rewritten: it holds an SMTP password.
if [ ! -f "$ETC_DIR/notify.env" ] && [ -f "$REPO_DIR/deploy/notify.env.example" ]; then
  run "seed $ETC_DIR/notify.env from the template" install -m 0640 -g "$SERVICE_USER" \
    "$REPO_DIR/deploy/notify.env.example" "$ETC_DIR/notify.env"
  echo "bootstrap: $ETC_DIR/notify.env carries placeholders -- fill them in to receive a mail when a unit fails"
fi
# The calendar both live units read before a window opens. Seeded once and never rewritten, like the other three, so an
# operator's own rows -- a seat's next unlock, a date the venue announced late -- survive every deploy. A host without
# it refuses every window by name (the reader exits 1 and says which file), which is the safe direction of a missing
# input; this line is what keeps that from being the first session's failure.
if [ ! -f "$ETC_DIR/calendar.yaml" ] && [ -f "$REPO_DIR/deploy/calendar.yaml" ]; then
  run "seed $ETC_DIR/calendar.yaml from the template" install -m 0640 -g "$SERVICE_USER" \
    "$REPO_DIR/deploy/calendar.yaml" "$ETC_DIR/calendar.yaml"
  echo "bootstrap: $ETC_DIR/calendar.yaml holds the token and macro dates; add a row before a known release"
fi

if [ "$DRY_RUN" = 0 ]; then
  echo
  echo "bootstrap: done. The files a seat reads are the operator's:"
  echo "  $ETC_DIR/live.env          the account's shared credentials (0640 root:$SERVICE_USER)"
  echo "  $ETC_DIR/live-<seat>.yaml/.env  each seat's instrument, size and quoting shape (written by --ops seat)"
  echo "The seats are the lines of $ETC_DIR/seats; each is the pair toyquant-live@<seat> / toyquant-relay@<seat>."
fi
