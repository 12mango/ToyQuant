#!/usr/bin/env python3
"""Write a seat's two files on the host, from a spec, atomically -- the `--ops seat` action's writer.

Seat 1 is two files an operator wrote by hand (`/etc/toyquant/live.yaml` and `live.env`); a second seat needs the same pair
under its own name. Handing that to a human on every seat is how a deploy ends up waiting for somebody to remember an
`install` command, so this tool is the writer: it renders `/etc/toyquant/live-<seat>.yaml` from the *shipped*
`config/live.example.yaml` (the shape a deploy already proves) and `/etc/toyquant/live-<seat>.env` from the facts it is
given, checks both, and only then moves them into place.

The three refusals are the ones that would otherwise be a 13:30 red:

  * a port another seat's files already hold -- the host's `live*.env` names them, and two relays cannot bind one address;
  * `max_exposure_usd` above the template's own ceiling -- one account carries both ledgers, so a seat may not raise the
    sum; halving it per seat is what keeps the old ceiling true of the pair;
  * a key it does not know, by name, rather than a line silently not written (the reason `live_config.py` exists).

`--dry-run` prints both files and writes nothing, which is what a review reads. `--self-test` builds a seat in a temporary
directory and asserts the refusals plus a clean `live_config.py --check`, so the writer is proved on a box with no host on it.

    python3 deploy/seat_files.py --seat nes \
        --key instrument,market_port,order_port,contract_size,tick,lot,max_exposure_usd \
        --value NES-USDT-SWAP,8767,8768,10,0.0001,1,100
    python3 deploy/seat_files.py --seat nes --manifest config/seats/nes.yaml \
        --profile profiles/nes_v1.yaml --dry-run
#
# Phase 1 Stage 2 renders from the manifest: the seat's config is the profile it names (order record pointed at the seat's
# own prefix, the inventory limit left for `install_profile.sh` to derive) and the env is the manifest's facts **plus the
# seat's own lines, preserved** (a re-render no longer drops `EXPOSURE_SHARE`, the instrument code or an operator
# override). `--key/--value` is the pre-manifest path and stays for compatibility. The two paths share one atomic install
# (`write_rendered`), so nothing is written by two tools.
"""

import argparse
import datetime
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

import yaml

# The keys a seat's spec may set, and the line each one lands on. Anything else is refused by name: `kill_switch_loss_usd`
# or `starting_cash` are the operator's to set on seat 1 and to copy, not for a writer to invent.
YAML_KEYS = {
    "instrument": ("symbol", r"(?m)^(\s*)symbol:.*$"),
    "record_orders": ("record_orders", r"(?m)^(\s*)record_orders:.*$"),
    "max_exposure_usd": ("max_exposure_usd", r"(?m)^(\s*)max_exposure_usd:.*$"),
    "order_size": ("order_size", r"(?m)^(\s*)order_size:.*$"),
    "inventory_limit": ("inventory_limit", r"(?m)^(\s*)inventory_limit:.*$"),
}
ENV_KEYS = ("contract_size", "tick", "lot")
# A seat may trade hours other than the template's 12:30-15:32, and the hours live in the seat's own env file
# because they are a property of that instrument: the bootstrap turns them into timer drop-ins.
WINDOW_KEYS = {"window_start": "WINDOW_START", "window_stop": "WINDOW_STOP"}
# The group the unit runs as, and therefore the group its two files must carry: `install -m 0640 -g` is what the
# bootstrap does for seat 1, and this reader has to do the same or the seat is unreadable to the only account that
# reads it.
GROUP = os.environ.get("TOYQUANT_GROUP", "toyquant")


def parse_assignments(keys, values):
    allowed = (set(YAML_KEYS) | set(ENV_KEYS) | set(WINDOW_KEYS)
               | {"market_port", "order_port", "order_inst_code", "exposure_cap_source"})
    if len(keys) != len(values):
        raise SystemExit(f"seat_files: {len(keys)} key(s) against {len(values)} value(s) -- they are zipped, so they must match")
    spec = {}
    for key, value in zip(keys, values):
        if key not in allowed:
            raise SystemExit(f"seat_files: unknown key '{key}'; a seat takes {', '.join(sorted(allowed))}")
        spec[key] = value
    return spec


def account_budget(repo):
    """The account's write-time budget: `config/account_policy.yaml`'s `max_total_ceiling_usd`.

    Phase 2: the ceiling sum is checked against this, not against the template's example 200. The policy also carries
    `max_ceiling_to_equity`, the run-time equity-scaled refusal that `seat_inventory.sh` enforces on the host.
    """
    path = Path(repo) / "config" / "account_policy.yaml"
    if path.is_file():
        policy = yaml.safe_load(path.read_text(errors="replace")) or {}
        budget = policy.get("max_total_ceiling_usd")
        if budget:
            return float(budget)
    return 200.0  # the template's example ceiling, before the policy existed


def check_spec(seat, spec, budget):
    if not re.fullmatch(r"[a-z0-9]+", seat):
        raise SystemExit(f"seat_files: seat '{seat}' must be lower-case letters and digits: it becomes a unit name")
    instrument = spec.get("instrument", "")
    if instrument and not re.fullmatch(r"[A-Z0-9]+-(USDT|USD)-SWAP", instrument):
        raise SystemExit(f"seat_files: instrument '{instrument}' is not a venue perpetual like BTC-USDT-SWAP")
    for name in ("market_port", "order_port"):
        port = spec.get(name, "")
        if port and not re.fullmatch(r"\d{2,5}", port):
            raise SystemExit(f"seat_files: {name} '{port}' is not a port")
    market, order = spec.get("market_port"), spec.get("order_port")
    if market and order and market == order:
        raise SystemExit(f"seat_files: market_port and order_port are both {market}; the relay binds two addresses")
    ceiling = spec.get("max_exposure_usd")
    if ceiling:
        try:
            ceiling_value = float(ceiling)
        except ValueError:
            raise SystemExit(f"seat_files: max_exposure_usd '{ceiling}' is not a number")
        if ceiling_value <= 0 or ceiling_value > budget:
            raise SystemExit(f"seat_files: max_exposure_usd {ceiling} is outside (0, {budget:g}]; one account "
                             f"carries every seat, so a seat may not exceed the account policy's max_total_ceiling_usd")
    record = spec.get("record_orders")
    if record and not record.startswith("/"):
        raise SystemExit(f"seat_files: record_orders '{record}' must be an absolute path (the unit's StateDirectory owns it)")
    # Two env facts a new seat needs but the manifest used to leave to two `--ops set-env` dispatches after the render
    # (2026-12-29 AEON: seat render, stop, set-env RELAY_ORDER_INST_CODE, set-env EXPOSURE_CAP_SOURCE, deploy, seat-start).
    # Carrying them in the manifest makes `--ops seat` render the complete pair; absent keys keep the seat's existing env
    # lines (the UP/NES/DNA host-set shape) so a re-render still preserves what the operator put there.
    code = spec.get("order_inst_code")
    if code and not re.fullmatch(r"\d+", str(code)):
        raise SystemExit(f"seat_files: order_inst_code '{code}' is not the venue's numeric instrument id")
    cap = spec.get("exposure_cap_source")
    if cap and cap not in ("profile", "share"):
        raise SystemExit(f"seat_files: exposure_cap_source '{cap}' must be profile or share")


def render_yaml(template, seat, spec):
    text = template
    values = {key: spec[key] for key in YAML_KEYS if key in spec}
    for key, value in values.items():
        yaml_name, pattern = YAML_KEYS[key]
        text, count = re.subn(pattern, lambda m, v=value, k=yaml_name: f"{m.group(1)}{k}: {v}", text)
        if count != 1:
            raise SystemExit(f"seat_files: the template has {count} '{key}' line(s); it must have exactly one")
    for name, template_key in (("market_port", "market_endpoint"), ("order_port", "venue_endpoint")):
        if name not in spec:
            continue
        text, count = re.subn(rf"(?m)^(\s*){template_key}:.*$",
                              lambda m, v=spec[name], k=template_key: f"{m.group(1)}{k}: 127.0.0.1:{v}", text)
        if count != 1:
            raise SystemExit(f"seat_files: the template has {count} '{template_key}' line(s)")
    if "record_orders" not in spec:
        text, count = re.subn(r"(?m)^(\s*)record_orders:.*$",
                              lambda m: f"{m.group(1)}record_orders: /var/lib/toyquant/live-{seat}", text)
        if count != 1:
            raise SystemExit("seat_files: the template has no single record_orders line")
    return text


def render_env(seat, spec, existing=""):
    """The env a seat reads: its rendered facts, plus every line this writer does not own, unchanged.

    The writer owns the instrument, contract, ports and window lines. A seat's other env -- `EXPOSURE_SHARE`, the
    per-seat `RELAY_ORDER_INST_CODE`, an operator's venue override, a comment -- belongs to the seat, and until
    2026-12-07 a render rewrote the whole file and dropped them: the 2026-12-07 live batch paid six `--ops set-env`
    dispatches after three renders for exactly those two keys, which were then set by hand and could drift from the
    manifest. Keeping the non-managed lines makes a re-render one step and leaves the seat's own facts where its owner
    put them.
    """
    managed = {"RELAY_INSTRUMENT", "RELAY_CONTRACT_SIZE", "RELAY_TICK_SIZE", "RELAY_LOT_SIZE",
               "RELAY_QUANTITY_SCALE", "RELAY_ORDER_INST_TYPE", "RELAY_MARKET_LISTEN",
               "RELAY_ORDER_LISTEN", "WINDOW_START", "WINDOW_STOP"}
    # The two manifest-carried env facts are managed only when the manifest names them: a seat whose manifest omits them
    # keeps its own lines (the host-set UP/NES/DNA shape), so a re-render cannot drop them.
    if "order_inst_code" in spec:
        managed.add("RELAY_ORDER_INST_CODE")
    if "exposure_cap_source" in spec:
        managed.add("EXPOSURE_CAP_SOURCE")
    kept = []
    for line in existing.splitlines():
        if not line.strip() or line.startswith("# Seat "):
            continue
        if line.split("=", 1)[0].strip() in managed:
            continue
        kept.append(line)
    lines = [f'# Seat "{seat}": the instrument\'s facts and its two ports, no credential -- the templates load live.env first.']
    for key, name in (("instrument", "RELAY_INSTRUMENT"), ("contract_size", "RELAY_CONTRACT_SIZE"),
                      ("tick", "RELAY_TICK_SIZE"), ("lot", "RELAY_LOT_SIZE")):
        if key in spec:
            lines.append(f"{name}={spec[key]}")
    lines.append("RELAY_QUANTITY_SCALE=1000000")
    lines.append("RELAY_ORDER_INST_TYPE=SWAP")
    for key, name in (("market_port", "RELAY_MARKET_LISTEN"), ("order_port", "RELAY_ORDER_LISTEN")):
        if key in spec:
            lines.append(f"{name}=127.0.0.1:{spec[key]}")
    for key, name in WINDOW_KEYS.items():
        if key in spec:
            lines.append(f"{name}={spec[key]}")
    if "order_inst_code" in spec:
        lines.append(f"RELAY_ORDER_INST_CODE={spec['order_inst_code']}")
    if "exposure_cap_source" in spec:
        lines.append(f"EXPOSURE_CAP_SOURCE={spec['exposure_cap_source']}")
    lines += kept
    return "\n".join(lines) + "\n"


def load_manifest(manifest_path):
    """A seat's one file (`config/seats/<seat>.yaml`), the single source the writer renders from (Phase 1 Stage 2)."""
    path = Path(manifest_path)
    if not path.is_file():
        raise SystemExit(f"seat_files: no manifest {path}; a seat is one file, config/seats/<seat>.yaml")
    manifest = yaml.safe_load(path.read_text(errors="replace")) or {}
    for key in ("instrument", "profile", "ceiling", "ports", "contract_size", "tick_size", "lot_size"):
        if key not in manifest:
            raise SystemExit(f"seat_files: {path} names no '{key}'; a seat manifest needs it")
    return manifest


def manifest_to_spec(manifest):
    """The manifest's field names, into the spec dict `render_env` already consumes."""
    window = manifest.get("window") or {}
    spec = {
        "instrument": manifest["instrument"],
        "max_exposure_usd": str(manifest["ceiling"]),
        "contract_size": str(manifest["contract_size"]),
        "tick": str(manifest["tick_size"]),
        "lot": str(manifest["lot_size"]),
        "market_port": str(manifest["ports"]["market"]),
        "order_port": str(manifest["ports"]["order"]),
    }
    if "start" in window:
        spec["window_start"] = window["start"]
    if "stop" in window:
        spec["window_stop"] = window["stop"]
    if manifest.get("order_inst_code") not in (None, ""):
        spec["order_inst_code"] = str(manifest["order_inst_code"])
    if manifest.get("exposure_cap_source"):
        spec["exposure_cap_source"] = str(manifest["exposure_cap_source"])
    return spec


def render_yaml_from_profile(profile_path, seat):
    """The seat's config is the profile, with one overlay: the order record is the seat's own prefix.

    `inventory_limit` is left as the profile's placeholder: `install_profile.sh` derives it at the applying venue's mark
    (the owner's rule of 2026-12-01), so the writer renders the strategy and the apply derives the size.
    """
    path = Path(profile_path)
    if not path.is_file():
        raise SystemExit(f"seat_files: {profile_path} (the seat's profile) is not a file")
    text = path.read_text()
    text, count = re.subn(r"(?m)^(\s*)record_orders:.*$",
                          lambda m: f"{m.group(1)}record_orders: /var/lib/toyquant/live-{seat}", text)
    if count != 1:
        raise SystemExit(f"seat_files: {path} has {count} record_orders line(s); the seat prefix needs exactly one")
    return text


def active_seat_names(etc):
    """The seats the host says it runs, from `/etc/toyquant/seats`; None when the file is absent (a legacy host).

    A seat's pair is only a budget claim while the seat can trade. A retired seat keeps its two files (`--ops
    retire-seat` backs them up and drops the line), and a left-behind pair spends a ceiling on an account it cannot
    touch: measured 2026-12-09, the host's `live-ol.yaml` (10.32) and the folded plain unit's `live.yaml` (200) put the
    sum at 751.4 against the 750 policy and refused the UP/NES render.
    """
    path = Path(etc) / "seats"
    if not path.exists():
        return None
    names = set()
    for line in path.read_text(errors="replace").splitlines():
        name = line.split("#", 1)[0].strip()
        if name:
            names.add(name)
    return names


def existing_seats(etc):
    """What the host's *active* seats already carry: each ceiling and its two ports, seat 1 included.

    Read from the files rather than from a registry, because the files are what the units start from -- a seat enabled in
    `/etc/toyquant/seats` whose config was edited by hand is still a seat, and a sum that trusted a list would miss it.
    **A config with no env beside it is not a seat**: the two files are one seat's pair (the env carries the instrument
    and the ports, and the units load it), so a retired seat's leftover yaml must not spend a ceiling on an account it
    cannot trade. Measured 2026-12-07: `/etc/toyquant/live-1.yaml` (160 USD) survived the fold with no `live-1.env` and
    pushed the writer's sum over the account policy on the first render after the resizing.
    **A pair whose seat is not active is not a claim either** (2026-12-09): a named seat's pair counts only while the
    seat is listed, and seat 1's plain pair counts only until the fold renders `live-up.yaml` -- after that the plain
    unit is retired and the deploy's bootstrap re-seeds `live.yaml` from the template on every deploy, so the file is
    not evidence that seat 1 trades.
    """
    names = active_seat_names(etc)
    up_rendered = (Path(etc) / "live-up.yaml").exists()

    def active(path):
        if not path.with_suffix(".env").exists():
            return False
        if names is None:
            return True
        if path.name == "live.yaml":
            return not up_rendered
        return path.name[len("live-"):-len(".yaml")] in names

    ceilings, ports = {}, {}
    for path in sorted(Path(etc).glob("live*.yaml")):
        if not active(path):
            continue
        match = re.search(r"(?m)^\s*max_exposure_usd:\s*([0-9.]+)", path.read_text(errors="replace"))
        if match:
            ceilings[path.name] = float(match.group(1))
    for path in sorted(Path(etc).glob("live*.env")):
        # The port check stays on **every** env file, active or not: a false collision only refuses a render, and an
        # env whose yaml is gone may still be the file a unit's drop-in names. The budget is the side that must count
        # only seats that can trade.
        for name, value in re.findall(r"(?m)^(RELAY_(?:MARKET|ORDER)_LISTEN)=127\.0\.0\.1:(\d+)", path.read_text(errors="replace")):
            ports.setdefault(path.name, {})[name] = value
    return ceilings, ports


def check_against_host(etc, seat, spec, budget):
    """The two facts only the whole host can answer: what the seats' ceilings sum to, and which ports are taken."""
    ceilings, ports = existing_seats(etc)
    yaml_name, env_name = f"live-{seat}.yaml", f"live-{seat}.env"
    mine = float(spec.get("max_exposure_usd") or 0)
    total = sum(value for name, value in ceilings.items() if name != yaml_name) + mine
    if total > budget:
        detail = ", ".join(f"{name}={value:g}" for name, value in sorted(ceilings.items()) if name != yaml_name)
        raise SystemExit(f"seat_files: the seats' ceilings would sum to {total:g} against the account policy's {budget:g} "
                         f"({detail + ', ' if detail else ''}{yaml_name}={mine:g}); one account carries every seat, so the sum "
                         f"is the budget and each seat takes a share of it")
    for name in ("market_port", "order_port"):
        port = spec.get(name)
        if not port:
            continue
        for other, entries in ports.items():
            if other == env_name:
                continue
            for variable, value in entries.items():
                if value == port:
                    raise SystemExit(f"seat_files: {name} {port} is already {other}'s {variable}; two seats cannot bind it")


def carry_over(etc, seat, spec):
    """Fill the keys this call did not name from the files the seat already has.

    `--ops seat` used to re-render both files from the shipped template, so a call that named two window keys rewrote the
    instrument, the ceiling and the ports with the template's defaults: measured 2026-12-01, NES came back as
    BTC-USDT-SWAP with no ports and its inventory check failed. A command that changes two keys must not change the rest,
    so the seat's own files are the source for anything the caller left out.
    """
    env = Path(etc) / f"live-{seat}.env"
    yaml_file = Path(etc) / f"live-{seat}.yaml"
    pairs = {"instrument": "RELAY_INSTRUMENT", "contract_size": "RELAY_CONTRACT_SIZE",
             "tick": "RELAY_TICK_SIZE", "lot": "RELAY_LOT_SIZE"}
    if env.is_file():
        for line in env.read_text(errors="replace").splitlines():
            if "=" not in line or line.lstrip().startswith("#"):
                continue
            name, value = line.split("=", 1)
            for key, env_name in pairs.items():
                if name == env_name and key not in spec:
                    spec[key] = value.strip()
            for key, env_name in WINDOW_KEYS.items():
                if name == env_name and key not in spec:
                    spec[key] = value.strip()
            for key, env_name in (("market_port", "RELAY_MARKET_LISTEN"), ("order_port", "RELAY_ORDER_LISTEN")):
                if name == env_name and key not in spec:
                    spec[key] = value.strip().rsplit(":", 1)[-1]
    if yaml_file.is_file() and "max_exposure_usd" not in spec:
        match = re.search(r"(?m)^\s*max_exposure_usd:\s*([0-9.]+)", yaml_file.read_text(errors="replace"))
        if match:
            spec["max_exposure_usd"] = match.group(1)
    return spec


def install(etc, repo, seat, spec, dry_run=False):
    template_path = Path(repo) / "config" / "live.example.yaml"
    template = template_path.read_text()
    budget = account_budget(repo)
    check_spec(seat, spec, budget)
    check_against_host(etc, seat, spec, budget)
    yaml_text = render_yaml(template, seat, spec)
    env_path = Path(etc) / f"live-{seat}.env"
    existing = env_path.read_text(errors="replace") if env_path.is_file() else ""
    env_text = render_env(seat, spec, existing)
    return write_rendered(etc, repo, seat, yaml_text, env_text, dry_run)


def write_rendered(etc, repo, seat, yaml_text, env_text, dry_run=False, hold_new_scheduled=False):
    """Install the two rendered files atomically (dry-run prints and writes nothing), and name the seat in `seats`.

    `hold_new_scheduled` (manifest path only): a seat just added to `seats` whose rendered config carries a `schedule:`
    block is an all-day seat with no window timer, so until `--ops seat-start` runs it is a *dark* scheduled seat to
    `deploy/reject_guard_seats.sh` (45 s grace). Writing `/etc/toyquant/stopped-<seat>` here closes the gap at the
    source and removes the `--ops stop` dispatch the 2026-12-29 AEON launch needed between the render and the deploy;
    `--ops seat-start` clears the hold on a successful start, and a failed start leaves it (the seat is still stopped on
    purpose). An already-listed seat (a sizing fill) never gets a hold written by a re-render.
    """
    yaml_path = Path(etc) / f"live-{seat}.yaml"
    env_path = Path(etc) / f"live-{seat}.env"
    if dry_run:
        print(f"== would write {yaml_path}\n{yaml_text}== would write {env_path}\n{env_text}", end="")
        return 0
    stamp = datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%dT%H%M%SZ")
    with tempfile.TemporaryDirectory(dir=str(etc)) as scratch:
        staged_yaml = Path(scratch) / "live.yaml"
        staged_env = Path(scratch) / "live.env"
        staged_yaml.write_text(yaml_text)
        staged_env.write_text(env_text)
        # The same reader the unit runs, on the file that is about to become the unit's config: a seat that passes here
        # cannot fail at `ExecStartPre`, which is the difference between a deploy log and a 13:30 restart loop.
        check = subprocess.run([sys.executable, str(Path(repo) / "tools" / "live" / "live_config.py"),
                                "--check", str(staged_yaml)], capture_output=True, text=True)
        if check.returncode != 0:
            raise SystemExit(f"seat_files: live_config.py refused the rendered seat config:\n{check.stdout}{check.stderr}")
        print(f"seat_files: {check.stdout.strip()}")
        for source, target in ((staged_yaml, yaml_path), (staged_env, env_path)):
            if target.exists():
                backup = target.with_name(target.name + f".{stamp}")
                shutil.copy2(target, backup)
                print(f"seat_files: backed up {target} -> {backup}")
            os.chmod(source, 0o640)
            shutil.move(str(source), str(target))
            # **The group is what makes the file readable to the account the unit runs as.** `chmod 0640` alone writes
            # `root:root`, and the unit's `ExecStartPre` then dies with `Permission denied` -- measured 2026-11-29, the
            # NES seat's five failed starts in thirty seconds. A non-root run (the self-test) cannot chown, so the
            # failure is only fatal when this process could have done it.
            try:
                shutil.chown(target, group=GROUP)
            except (LookupError, PermissionError, OSError) as error:
                if os.geteuid() == 0:
                    raise SystemExit(f"seat_files: could not give {target} to group {GROUP} ({error}); the unit runs "
                                     f"as that group and would not be able to read its own config")
                print(f"seat_files: left {target}'s group alone ({error}); a root install sets it")
            print(f"seat_files: wrote {target}")
    seats = Path(etc) / "seats"
    named = [line.strip() for line in seats.read_text().splitlines()] if seats.exists() else []
    added = seat not in named
    if added:
        seats.write_text("\n".join(named + [seat]) + "\n")
        print(f"seat_files: added '{seat}' to {seats}")
    else:
        print(f"seat_files: {seats} already names '{seat}'")
    if hold_new_scheduled and added:
        hold = Path(etc) / f"stopped-{seat}"
        stamp = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
        note = (f"{int(datetime.datetime.now(datetime.timezone.utc).timestamp())} {stamp} new scheduled seat held by "
                f"--ops seat (rendered from manifest); cleared by --ops seat-start\n")
        if dry_run:
            print(f"== would write {hold} (new scheduled seat hold; the guard skips a held inactive seat)\n{note}", end="")
        else:
            hold.write_text(note)
            try:
                os.chmod(hold, 0o640)
            except OSError:
                pass
            try:
                shutil.chown(hold, group=GROUP)
            except (LookupError, PermissionError, OSError) as error:
                if os.geteuid() == 0:
                    raise SystemExit(f"seat_files: could not give {hold} to group {GROUP} ({error}); the guard runs as "
                                     f"root and reads it as {GROUP}")
                print(f"seat_files: left {hold}'s group alone ({error}); a root install sets it")
            print(f"seat_files: wrote the new-seat hold {hold} (the guard skips a held inactive seat; "
                  f"--ops seat-start clears it)")
    return 0


def install_from_manifest(etc, repo, seat, manifest_path, profile_path, dry_run=False):
    """Render one seat from its manifest (Phase 1 Stage 2).

    The config is the profile (with the order record pointed at the seat's own prefix and the limit left as the
    profile's placeholder for `install_profile.sh` to derive) and the env is the manifest's facts -- so the manifest is
    the one place a seat is authored, and the profile is the one place its strategy is. The ceiling/floor/port agreement
    is `tools/gate/check_seats.py`'s proof; here the ceiling and the ports are only bounded against the template and the
    host, as in the `--key/--value` path.
    """
    manifest = load_manifest(manifest_path)
    spec = manifest_to_spec(manifest)
    budget = account_budget(repo)
    check_spec(seat, spec, budget)
    check_against_host(etc, seat, spec, budget)
    yaml_text = render_yaml_from_profile(profile_path, seat)
    env_path = Path(etc) / f"live-{seat}.env"
    existing = env_path.read_text(errors="replace") if env_path.is_file() else ""
    env_text = render_env(seat, spec, existing)
    scheduled = bool((yaml.safe_load(yaml_text) or {}).get("schedule"))
    return write_rendered(etc, repo, seat, yaml_text, env_text, dry_run, hold_new_scheduled=scheduled)


def self_test():
    repo = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory() as etc:
        good = {"instrument": "NES-USDT-SWAP", "market_port": "8767", "order_port": "8768",
                "contract_size": "10", "tick": "0.0001", "lot": "1", "max_exposure_usd": "100"}
        install(etc, str(repo), "nes", good)
        written = (Path(etc) / "live-nes.yaml").read_text()
        assert "symbol: NES-USDT-SWAP" in written, written
        assert "127.0.0.1:8767" in written and "127.0.0.1:8768" in written, written
        assert "record_orders: /var/lib/toyquant/live-nes" in written, written
        assert (Path(etc) / "live-nes.env").read_text().startswith('# Seat "nes"')
        assert "nes" in (Path(etc) / "seats").read_text()
        # Idempotent: a second run does not duplicate the seat name.
        install(etc, str(repo), "nes", good)
        assert (Path(etc) / "seats").read_text().count("nes") == 1
        # A re-render keeps the seat's own env lines: the 2026-12-07 batch lost EXPOSURE_SHARE and the per-seat
        # instrument code to a render and then paid six set-env dispatches to put them back.
        env_path = Path(etc) / "live-nes.env"
        env_path.write_text(env_path.read_text() + "EXPOSURE_SHARE=0.2\nRELAY_ORDER_INST_CODE=514294\n# a note\n")
        install(etc, str(repo), "nes", good)
        env_text = env_path.read_text()
        assert "EXPOSURE_SHARE=0.2" in env_text and "RELAY_ORDER_INST_CODE=514294" in env_text, env_text
        assert "# a note" in env_text, env_text
        assert env_text.count("RELAY_MARKET_LISTEN=") == 1, env_text
        assert env_text.count("EXPOSURE_SHARE=") == 1, env_text
        # The whole-host facts: an existing seat 1 ceiling and a port another seat holds. The budget is the account
        # policy's max_total_ceiling_usd (config/account_policy.yaml), not the template's example 200 -- read it here
        # rather than spelling 750: the owner moved the write-time absolute to 1.5 x E on 2026-12-23 (750 -> 2956.14),
        # and a self-test that hardcodes the old literal refuses a correct policy.
        budget = account_budget(str(repo))
        high = budget - 50          # a seat-1 ceiling close to the budget; +40 stays inside it
        (Path(etc) / "live.yaml").write_text(f"engine:\n  symbol: UP-USDT-SWAP\n  max_exposure_usd: {high:.2f}\n")
        (Path(etc) / "live.env").write_text("RELAY_MARKET_LISTEN=127.0.0.1:8765\nRELAY_ORDER_LISTEN=127.0.0.1:8766\n")
        (Path(etc) / "live-other.env").write_text("RELAY_MARKET_LISTEN=127.0.0.1:8769\n")
        for extra, needle in ((dict(good, max_exposure_usd="100"), f"sum to {high + 100:g}"),      # high + 100 > budget
                              (dict(good, max_exposure_usd="40", market_port="8769"), "already live-other.env's")):
            try:
                install(etc, str(repo), "nes", extra)
            except SystemExit as error:
                assert needle in str(error), (needle, str(error))
            else:
                raise AssertionError(f"seat_files accepted {extra} against the host's files")
        # high + 40 is inside the policy budget, so this one is written.
        install(etc, str(repo), "nes", dict(good, max_exposure_usd="40"))
        assert "nes" in (Path(etc) / "seats").read_text()
        (Path(etc) / "live.yaml").unlink()
        for spec, needle in ((dict(good, market_port="8765"), "already live.env's"),
                             (dict(good, max_exposure_usd=f"{budget + 50:.2f}"), "may not exceed"),
                             (dict(good, instrument="nes"), "not a venue perpetual"),
                             (dict(good, market_port="8768"), "both")):
            try:
                install(etc, str(repo), "nes", spec)
            except SystemExit as error:
                assert needle in str(error), (needle, str(error))
            else:
                raise AssertionError(f"seat_files accepted {spec}")
        try:
            parse_assignments(["kill_switch_loss_usd"], ["50"])
        except SystemExit as error:
            assert "unknown key" in str(error)
        else:
            raise AssertionError("seat_files accepted a key that is not a seat's")
        # A config with no env beside it is a retired seat's leftover, not a seat: it must not spend the budget
        # (2026-12-07: the host's /etc/toyquant/live-1.yaml was one). The orphan ceiling (just over the budget)
        # would refuse this 100 ceiling if it were counted.
        (Path(etc) / "live-orphan.yaml").write_text(f"engine:\n  max_exposure_usd: {budget + 40:.2f}\n")
        install(etc, str(repo), "nes", dict(good, max_exposure_usd="100"))
        (Path(etc) / "live-orphan.yaml").unlink()
    # The active-seat budget (2026-12-09): a retired seat's pair and the folded plain unit's config are not claims.
    # The host carried live-ol.yaml (10.32) and the folded live.yaml (200) and refused the UP/NES render at 751.4 > 750.
    with tempfile.TemporaryDirectory() as etc_fold:
        etc_fold = Path(etc_fold)
        (etc_fold / "seats").write_text("nes\n")
        (etc_fold / "live-up.yaml").write_text("engine:\n  max_exposure_usd: 100\n")
        (etc_fold / "live-up.env").write_text("RELAY_INSTRUMENT=NES-USDT-SWAP\n")
        fold_budget = account_budget(str(repo))
        big = f"{fold_budget + 40:.2f}"
        (etc_fold / "live.yaml").write_text(f"engine:\n  max_exposure_usd: {big}\n")     # the folded plain unit
        (etc_fold / "live.env").write_text("RELAY_API_KEY=secret\n")
        (etc_fold / "live-retired.yaml").write_text(f"engine:\n  max_exposure_usd: {big}\n")  # a retired named seat
        (etc_fold / "live-retired.env").write_text("RELAY_INSTRUMENT=NES-USDT-SWAP\n")
        # big + big would refuse; only the active up (100) and the rendered nes (100) count: 200 <= the budget.
        install(str(etc_fold), str(repo), "nes", dict(good, max_exposure_usd="100"))
        assert (etc_fold / "live-nes.yaml").exists()
        # The same two files with live-up.yaml gone: the plain pair counts again (a pre-fold host), so the sum refuses.
        (etc_fold / "live-up.yaml").unlink()
        try:
            install(str(etc_fold), str(repo), "nes", dict(good, max_exposure_usd="100"))
        except SystemExit as error:
            assert "sum to" in str(error), str(error)
        else:
            raise AssertionError("seat_files counted the folded plain unit as gone and still accepted the sum")
    # The carry-over: a call that names only the window keys must leave the seat's own facts alone -- the defect this
    # function was written for, measured on NES 2026-12-01.
    with tempfile.TemporaryDirectory() as tmp:
        Path(tmp, "live-nes.env").write_text(
            "RELAY_INSTRUMENT=NES-USDT-SWAP\nRELAY_CONTRACT_SIZE=10\nRELAY_TICK_SIZE=0.0001\n"
            "RELAY_LOT_SIZE=1\nRELAY_MARKET_LISTEN=127.0.0.1:8767\nRELAY_ORDER_LISTEN=127.0.0.1:8768\n")
        Path(tmp, "live-nes.yaml").write_text("engine:\n  max_exposure_usd: 40\n")
        carried = carry_over(tmp, "nes", {"window_start": "01:00"})
        assert carried["instrument"] == "NES-USDT-SWAP", carried
        assert carried["market_port"] == "8767" and carried["order_port"] == "8768", carried
        assert carried["max_exposure_usd"] == "40", carried
        assert carried["tick"] == "0.0001" and carried["contract_size"] == "10", carried
        assert carried["window_start"] == "01:00", carried
    # Phase 1 Stage 2: render a seat from its manifest -- the config is the profile (record prefix overlaid), the env the
    # manifest's facts. NES was retired on 2026-12-30 and its manifest removed from config/seats; the kept
    # profiles/nes_v1.yaml is still the fixture, with a temporary manifest built here so the proof does not depend on a
    # retired seat's tracked manifest. The proof is the byte-level agreement between manifest, profile and rendered files.
    with tempfile.TemporaryDirectory() as etc3:
        manifest_nes = Path(etc3) / "manifest-nes.yaml"
        manifest_nes.write_text(yaml.safe_dump({
            "instrument": "NES-USDT-SWAP", "profile": "profiles/nes_v1.yaml", "ceiling": 53.80, "floor": 50000,
            "ports": {"market": 8767, "order": 8768}, "contract_size": 10, "tick_size": 0.0001, "lot_size": 1,
            "window": {"start": "00:01", "stop": "24:00"}, "venue": "inherit", "bar": "self-test"},
            sort_keys=False))
        install_from_manifest(etc3, str(repo), "nes", str(manifest_nes), str(repo / "profiles" / "nes_v1.yaml"))
        rendered = (Path(etc3) / "live-nes.yaml").read_text()
        profile = (repo / "profiles" / "nes_v1.yaml").read_text()
        assert "symbol: NES-USDT-SWAP" in rendered, rendered
        # The render must carry the PROFILE's ceiling, whatever it is: a hardcoded value couples this self-test to one
        # number and breaks on every sizing change (measured 2026-12-07, the NES all-day table's 43.00 -> 53.80).
        profile_ceiling = next(line.split(":", 1)[1].strip() for line in profile.splitlines()
                               if line.strip().startswith("max_exposure_usd:"))
        assert f"max_exposure_usd: {profile_ceiling}" in rendered, rendered
        assert "record_orders: /var/lib/toyquant/live-nes" in rendered, rendered
        # The one overlay is the record prefix; the profile's strategy keys survive byte-for-byte.
        assert "reduce_only_exit: true" in rendered and "skew_limit: 500000000" in rendered, rendered
        env = (Path(etc3) / "live-nes.env").read_text()
        assert "RELAY_INSTRUMENT=NES-USDT-SWAP" in env, env
        assert "RELAY_CONTRACT_SIZE=10" in env and "RELAY_TICK_SIZE=0.0001" in env, env
        assert "RELAY_MARKET_LISTEN=127.0.0.1:8767" in env and "RELAY_ORDER_LISTEN=127.0.0.1:8768" in env, env
        # The window likewise comes from the manifest, not from a literal: the 2026-12-09 reporting-clock alignment moved
        # the NES window to the all-day 00:01-24:00, and a hardcoded pair would have pinned the old sessions forever.
        manifest = yaml.safe_load(manifest_nes.read_text())
        assert f"WINDOW_START={manifest['window']['start']}" in env, env
        assert f"WINDOW_STOP={manifest['window']['stop']}" in env, env
        # The manifest is the one author: the rendered config is the profile byte-for-byte, modulo the record prefix.
        profile_norecord = re.sub(r"(?m)^(\s*)record_orders:.*$", lambda m: m.group(1) + "record_orders: /var/lib/toyquant/live-nes", profile)
        assert rendered == profile_norecord, "rendered config diverged from the profile"
        # The new-seat hold: nes is a scheduled profile and was newly added to this host's seats -> the writer holds it
        # at the source (the 2026-12-29 AEON launch needed a separate `--ops stop` between seat and deploy, and a guard
        # tick in that gap could mail a dark-seat alarm). A re-render of an existing seat does not touch the hold.
        hold_path = Path(etc3) / "stopped-nes"
        assert hold_path.exists(), "a newly added scheduled seat got no hold"
        assert "cleared by --ops seat-start" in hold_path.read_text(), hold_path.read_text()
        hold_path.write_text("2026-12-29T03:00:00Z operator stop\
")
        install_from_manifest(etc3, str(repo), "nes", str(manifest_nes),
                              str(repo / "profiles" / "nes_v1.yaml"))
        assert hold_path.read_text() == "2026-12-29T03:00:00Z operator stop\
", "a re-render rewrote an existing seat's hold"
        # Manifest-carried env facts: order_inst_code + exposure_cap_source render into the env (2026-12-29 AEON spent
        # two set-env dispatches on exactly these two keys). Absent keys keep an existing line.
        manifest_path = Path(etc3) / "manifest-aeonlike.yaml"
        manifest_path.write_text(yaml.safe_dump({
            "instrument": "AEON-USDT-SWAP", "profile": "profiles/aeon_p2_canary.yaml", "ceiling": 6.0,
            "floor": 50000, "ports": {"market": 8785, "order": 8795}, "contract_size": 10, "tick_size": 0.00001,
            "lot_size": 1, "window": {"start": "00:01", "stop": "24:00"}, "venue": "inherit", "bar": "self-test",
            "order_inst_code": 381878, "exposure_cap_source": "profile"}, sort_keys=False))
        install_from_manifest(etc3, str(repo), "aeonx", str(manifest_path),
                              str(repo / "profiles" / "aeon_p2_canary.yaml"))
        aenv = (Path(etc3) / "live-aeonx.env").read_text()
        assert "RELAY_ORDER_INST_CODE=381878" in aenv and "EXPOSURE_CAP_SOURCE=profile" in aenv, aenv
        assert (Path(etc3) / "stopped-aeonx").exists(), "a newly added scheduled seat (aeonx) got no hold"
        # A windowed profile (no schedule) gets no hold: a first-class refusal to hold a seat that its window timer owns.
        manifest_win = Path(etc3) / "manifest-dna.yaml"
        manifest_win.write_text(yaml.safe_dump({
            "instrument": "DNA-USDT-SWAP", "profile": "profiles/dna_v1.yaml", "ceiling": 332.52, "floor": 50000,
            "ports": {"market": 8899, "order": 8900}, "contract_size": 10, "tick_size": 0.0001, "lot_size": 1,
            "window": {"start": "01:30", "stop": "04:30"}, "venue": "inherit", "bar": "self-test"},
            sort_keys=False))
        install_from_manifest(etc3, str(repo), "dnax", str(manifest_win), str(repo / "profiles" / "dna_v1.yaml"))
        assert not (Path(etc3) / "stopped-dnax").exists(), "a windowed seat was held as if it were scheduled"
    print("seat_files self-test OK (a seat rendered and checked, idempotent on seats, four refusals, one unknown key, "
          "a manifest render byte-identical to its profile, manifest env facts rendered, a new scheduled seat held at "
          "the source and a windowed one not, an existing hold left alone)")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--seat", help="the seat name: lower-case letters and digits")
    parser.add_argument("--key", help="comma-separated spec keys (the pre-manifest path)")
    parser.add_argument("--value", help="comma-separated values, zipped with --key")
    parser.add_argument("--manifest", help="the seat's manifest file (config/seats/<seat>.yaml): its profile is the config, its facts the env")
    parser.add_argument("--profile", help="the profile file the manifest names; required with --manifest")
    parser.add_argument("--etc", default="/etc/toyquant", help="where the host keeps live-<seat>.{yaml,env} and `seats`")
    parser.add_argument("--repo", default="/opt/toyquant", help="the deploy's tree (its config/live.example.yaml is the template)")
    parser.add_argument("--dry-run", action="store_true", help="print the two files and write nothing")
    parser.add_argument("--self-test", action="store_true", help="build a seat in a temp dir and prove the refusals")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    if not args.seat:
        parser.error("--seat is required")
    if args.manifest:
        if not args.profile:
            parser.error("--profile is required with --manifest")
        return install_from_manifest(args.etc, args.repo, args.seat, args.manifest, args.profile, args.dry_run)
    keys = args.key.split(",") if args.key else []
    values = args.value.split(",") if args.value else []
    spec = carry_over(args.etc, args.seat, parse_assignments(keys, values))
    return install(args.etc, args.repo, args.seat, spec, args.dry_run)


if __name__ == "__main__":
    sys.exit(main())
