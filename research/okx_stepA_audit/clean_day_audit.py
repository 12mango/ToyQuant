#!/usr/bin/env python3
"""Clean-day (2026-12-21+) Step A audit: record + journal + runtime status, read-only.

Used by `out/runtime/okx-p0/read_clean_20261221.sh` after it has pulled:
  out/runtime/okx-p0/clean_record_{up,nes}_<stamp>.csv
  out/runtime/okx-p0/clean_<stamp>.journal_{up,nes}.log
  out/runtime/okx-p0/clean_<stamp>.status_{up,nes}.log
Detects the seat's engine pid seat-aware (status-file runtime `pid=`, then the latest pid in the journal's
`-- toyquant-live@<seat>.service` section, then the legacy whole-slice mode), calls the existing record/journal
auditors on this slice, and reads the runtime JSON (jump_pauses / advance_skips / #4 / orders / refusals).
Writes JSON and prints a compact monitor summary. No live change.

    python3 clean_day_audit.py [--stamp S] [--label L] [--pids 'up=PID[,PID];nes=PID']
"""
from __future__ import annotations
import json
import re
import sys
from collections import Counter
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import record_audit as RA
import journal_audit as JA

ROOT = HERE.parents[1]
D = ROOT / 'out/runtime/okx-p0'
OUTROOT = Path.home() / 'tq-roots' / 'out' / 'windows' / 'okx-stepA-audit'


def arg(flag, default=None):
    a = sys.argv
    return a[a.index(flag) + 1] if flag in a else default


# --- seat-aware pid detection -------------------------------------------------------------------------------
# `--ops journal --seat <s>` prints every unit's journal; the seat's own journal is the
# `-- toyquant-live@<seat>.service` section, while the trailing "system context" section repeats other seats'
# lines. Counting over the whole slice therefore picks whichever seat logged most, not this seat's engine.
# Resolution order: explicit --pids > the seat status file's current pid (runtime `pid=`) > the latest engine
# pid in `-- toyquant-live@<seat>.service` > the legacy whole-slice mode (status file unavailable).
ENGINE_TAGS = ('I1', 'HEARTBEAT', 'I2', 'START', 'SHUTDOWN')
SECTION_RE = re.compile(r'^\s*(?:\d{4}-\d{2}-\d{2}T[0-9:.]+Z\s+)?--\s+(.*?)\s*$')
ENGINE_LINE_RE = re.compile(r'^\s*(?:(\d{4}-\d{2}-\d{2}T[0-9:.]+Z)\s+)?.*?bash\[(\d+)\]:\s*\[([A-Z0-9_]+)\]')
LEGACY_RE = re.compile(r'bash\[(\d+)\]:\s*\[(?:I1|HEARTBEAT|I2)\]')


def _legacy_counts(raw):
    counts = Counter()
    for line in raw.splitlines():
        m = LEGACY_RE.search(line)
        if m:
            counts[int(m.group(1))] += 1
    return counts


def detect_pid(journal_path):
    """Legacy whole-slice mode: most common pid on I1/HEARTBEAT/I2 lines (wrong when the slice has other units)."""
    counts = _legacy_counts(Path(journal_path).read_text(errors='replace'))
    return counts.most_common(1)[0][0] if counts else None


def journal_seat_pids(journal_path, seat):
    """Pids on engine lines inside `-- toyquant-live@<seat>.service`; returns {pid: (last_ts, last_index)}."""
    target = {f'toyquant-live@{seat}.service', f'toyquant-live@{seat}'}
    seen = {}
    in_seat = False
    for idx, raw in enumerate(Path(journal_path).read_text(errors='replace').splitlines()):
        m = SECTION_RE.match(raw)
        if m:
            in_seat = m.group(1).strip() in target
            continue
        if not in_seat:
            continue
        m = ENGINE_LINE_RE.match(raw)
        if not m or m.group(3) not in ENGINE_TAGS:
            continue
        pid = int(m.group(2))
        key = (m.group(1) or '', idx)
        if pid not in seen or key > seen[pid]:
            seen[pid] = key
    return seen


def status_seat_pids(status_path, seat):
    """Pids the `-- seat <seat>` status log names: runtime `pid=`, health line, `-- toyquant-live@<seat>` tail."""
    if not status_path or not Path(status_path).exists():
        return []
    pids = []

    def add(pid):
        if pid not in pids:
            pids.append(pid)

    in_runtime = in_tail = False
    for raw in Path(status_path).read_text(errors='replace').splitlines():
        # strip the ops/runner outer timestamp prefix: `  2026-...Z   ...`
        line = re.sub(r'^\s*\d{4}-\d{2}-\d{2}T[0-9:.]+Z\s?', '', raw)
        stripped = line.strip()
        if stripped.startswith('-- '):
            header = stripped[3:].strip()
            m = re.match(r'seat\s+(\S+)\s+runtime state\s*$', header)
            in_runtime = bool(m and (seat is None or m.group(1) == seat))
            m = re.match(r'toyquant-live@(\S+)\s*$', header)
            in_tail = bool(m and (seat is None or m.group(1) == seat))
            continue
        if in_runtime:
            m = re.match(r'^\s*pid=(\d+)\s*$', line)
            if m:
                add(int(m.group(1)))
                continue
        if in_tail:
            m = re.search(r'bash\[(\d+)\]:\s*\[(?:I1|HEARTBEAT|I2|START|SHUTDOWN)\]', line)
            if m:
                add(int(m.group(1)))
                continue
        m = re.search(r'health_schedule:.*\bpid=(\d+)\b', line)
        if m:
            add(int(m.group(1)))
    return pids


def resolve_pids(journal_path, seat=None, status_path=None, explicit=None):
    """Return (current, day, source) engine pid(s) for one seat's journal slice.

    `current` is the pid set `journal_audit` summarizes (the seat's current session; an explicit list may hold
    several); `day` lists every pid in the slice attributable to this seat, so a restarted day is visible without
    mixing another seat into the current-session numbers.
    """
    raw = Path(journal_path).read_text(errors='replace')
    journal_pids = set()
    for line in raw.splitlines():
        m = ENGINE_LINE_RE.match(line)
        if m and m.group(3) in ENGINE_TAGS:
            journal_pids.add(int(m.group(2)))
    unit = journal_seat_pids(journal_path, seat) if seat else {}
    unit_pids = set(unit)
    status = status_seat_pids(status_path, seat) if seat else []
    status_in_journal = [p for p in status if p in journal_pids]
    if explicit:
        current = list(explicit)
        day = sorted(unit_pids | set(status_in_journal) | set(current))
        return current, day, 'explicit'
    if status_in_journal:
        current = [status_in_journal[-1]]
        day = sorted((unit_pids | set(status_in_journal)) & journal_pids)
        return current, day, 'status'
    if unit:
        current = [max(unit, key=unit.get)]
        return current, sorted(unit_pids), 'journal-unit'
    counts = _legacy_counts(raw)
    current = [counts.most_common(1)[0][0]] if counts else []
    return current, sorted(current), 'journal-common'


def parse_pids_arg(text):
    """Parse `--pids`: `pid[,pid]` for every seat, or `seat=pid[,pid][;seat=pid[,pid]]`; (all, by_seat)."""
    if not text:
        return None, {}
    by_seat = {}
    if '=' in text:
        for part in text.split(';'):
            if '=' not in part:
                continue
            seat, csv = part.split('=', 1)
            pids = [int(x) for x in csv.split(',') if x.strip().isdigit()]
            if seat.strip() and pids:
                by_seat[seat.strip()] = pids
        return None, by_seat
    pids = [int(x) for x in text.split(',') if x.strip().isdigit()]
    return (pids or None), by_seat


def parse_status(path):
    """Read `-- seat <s> runtime state` key=value block + health_schedule + equity/position lines."""
    out = {'health_schedule': None, 'equity': None, 'position': None, 'pending': [], 'runtime': {}, 'starts': []}
    lines = Path(path).read_text(errors='replace').splitlines()
    in_runtime = False
    for raw in lines:
        # strip the ops/runner outer timestamp prefix: `  2026-...Z   ...`
        line = re.sub(r'^\s*\d{4}-\d{2}-\d{2}T[0-9:.]+Z\s?', '', raw)
        if '-- seat ' in line and 'runtime state' in line:
            in_runtime = True
            continue
        if in_runtime:
            m = re.match(r'^\s*([a-z_0-9]+)=(.*)$', line)
            if m and not line.lstrip().startswith('--'):
                out['runtime'][m.group(1)] = m.group(2).strip()
                continue
            if line.strip().startswith('-- '):
                in_runtime = False
        m = re.search(r'health_schedule:\s*(.*)$', line)
        if m:
            out['health_schedule'] = m.group(1).strip()
        m = re.search(r'"cmd":\s*"equity".*?"eq":\s*"([0-9.]+)"', line)
        if m:
            out['equity'] = float(m.group(1))
        m = re.search(r'"cmd":\s*"position".*?"rows":\s*(\[.*?\])', line)
        if m:
            try:
                out['position'] = json.loads(m.group(1))
            except Exception:
                out['position'] = m.group(1)
        m = re.search(r'"cmd":\s*"pending".*?"rows":\s*(\[.*?\])', line)
        if m:
            try:
                out['pending'] = json.loads(m.group(1))
            except Exception:
                pass
        m = re.search(r'\bstep=session', line)
        if m:
            out['starts'].append(line[-120:].strip())
    return out


def runtime_int(rt, key):
    try:
        return int(float(rt.get(key)))
    except (TypeError, ValueError):
        return None


def main():
    stamp = arg('--stamp')
    label = arg('--label', 'clean')
    global_pids, seat_pids = parse_pids_arg(arg('--pids'))
    if not stamp:
        latest = D / f'{label}_latest.txt'
        stamp = latest.read_text().split()[0] if latest.exists() else ''
    if not stamp:
        print('clean_day_audit: no stamp'); return 1
    outdir = OUTROOT / f'{label}_{stamp}'
    outdir.mkdir(parents=True, exist_ok=True)
    res = {'stamp': stamp, 'label': label, 'seats': {}}
    for seat in ('up', 'nes'):
        rec = D / f'{label}_record_{seat}_{stamp}.csv'
        jrn = D / f'{label}_{stamp}.journal_{seat}.log'
        sta = D / f'{label}_{stamp}.status_{seat}.log'
        entry = {'files': {'record': str(rec), 'journal': str(jrn), 'status': str(sta)}}
        if rec.exists() and rec.stat().st_size > 0:
            r, orders, first_map, rest_map, fill_map, cancel_map = RA.audit(seat, [str(rec)])
            entry['record'] = r
            RA.OUT = outdir
            # orders CSV with RTT columns
            import csv as _csv
            try:
                with (outdir / f'orders_{seat}.csv').open('w', newline='') as fh:
                    cols = ['seq', 'order_id', 'side', 'price', 'qty', 'clip', 'local_us', 'mid', 'order_rtt_ms',
                            'rest_rtt_ms', 'fill_rtt_ms', 'cancel_rtt_ms', 'order_age_book', 'shadow_decision']
                    w = _csv.DictWriter(fh, fieldnames=cols); w.writeheader()
                    for o in orders:
                        oid = o['order_id']; lu = int(o['local_us'] or 0)
                        def ms(getter):
                            g = getter.get(oid)
                            return round((g - lu) / 1e3, 1) if g and lu and g >= lu else ''
                        w.writerow({'seq': o['seq'], 'order_id': oid, 'side': o['side'], 'price': o['price'], 'qty': o['qty'],
                                    'clip': o['clip'], 'local_us': o['local_us'], 'mid': o['mid'],
                                    'order_rtt_ms': ms(first_map), 'rest_rtt_ms': ms(rest_map), 'fill_rtt_ms': ms(fill_map),
                                    'cancel_rtt_ms': ms(cancel_map), 'order_age_book': o['order_age_book'], 'shadow_decision': o['shadow_decision']})
            except Exception:
                pass
        if jrn.exists() and jrn.stat().st_size > 0:
            pids, day_pids, source = resolve_pids(jrn, seat, sta, seat_pids.get(seat, global_pids))
            pid = pids[0] if pids else None
            entry['engine_pid_detected'] = pid
            entry['engine_pids_audited'] = pids
            entry['engine_pids_day'] = day_pids
            entry['engine_pid_source'] = source
            if pids:
                heart, i1s, i2s, starts, shuts, gates, misc, tags = JA.parse([str(jrn)], seat, set(pids))
                entry['journal'] = JA.summarize(seat, heart, i1s, i2s, starts, shuts, gates, misc, tags)
                entry['journal']['scope'] = (f'auto-detected current pid {pid} (source={source}; '
                                             f'seat pids in slice: {",".join(str(p) for p in day_pids) or "none"})')
                entry['journal']['files'] = [str(jrn)]
                entry['journal_starts'] = starts[-6:]
                entry['journal_shutdowns'] = shuts[-4:]
        if sta.exists() and sta.stat().st_size > 0:
            entry['status'] = parse_status(sta)
        res['seats'][seat] = entry
    (outdir / 'clean_day_audit.json').write_text(json.dumps(res, indent=2) + '\n')

    # compact print
    for seat in ('up', 'nes'):
        e = res['seats'].get(seat, {})
        r = e.get('record'); j = e.get('journal'); st = e.get('status') or {}
        print(f'=== {seat} (stamp {stamp}) files: rec={bool(r)} jrn={bool(j)} status={bool(st.get("runtime"))}')
        if r:
            pos = r['position']
            print(f" record: rows={r['rows']} span={r['span_s']}s orders={r['orders']} cancels={r['cancels']} fills={r['trades']}"
                  f" notional=${r['fills']['notional']} final_pos={pos['final_ct']} max|pos|={pos['max_abs_ct']} t>=30={pos['time_ge30_s']}s")
            print(f"   order_rtt {r['order_rtt_ms']}")
            print(f"   cancel_rtt {r['cancel_rtt_ms']}")
            print(f"   gaps { {k:v for k,v in r['gaps_s'].items() if k!='gaps'} } bursts={r['bursts']}")
            print(f"   quote L1/L2(all): {r['quote_geometry']['spread_ticks']}; tick_bps {r['tick_bps']}; order_ct {r['order_ct']['p50']}; notional_p50 {r['order_notional_usd']['p50']}")
            print(f"   shadow {r['shadow']}")
        if j:
            print(f" journal: beats={j['heartbeats']} I1={j['i1']} states={j.get('states')} quote_age={j.get('quote_age_ms')}")
            print(f"   risk_pause {j.get('risk_pause')} pause_events(beats w/ increase)={j.get('pause_events')} blocked_beats={j.get('blocked_beats')} kill={j.get('kill_switch_any')} refused_last={j.get('refused_by_adapter_last')}")
            print(f"   tick_bps={j.get('tick_bps')} delta0_ticks={j.get('delta0_ticks')} delta0_bps={j.get('delta0_bps')} size_ct={j.get('size_ct')} notional={j.get('notional_usd')}")
            print(f"   I2 silent={j.get('i2_silent_share')} ev={j.get('i2_ev_bps')}")
        rt = st.get('runtime') or {}
        if rt:
            keys = ['regime', 'position_units', 'mid', 'last_transition_utc', 'depth_depletion_triggers_bid',
                    'depth_depletion_triggers_ask', 'adapter_cap', 'orders_sent', 'max_orders', 'refused_by_adapter',
                    'refused_delta', 'risk_paused', 'kill_switch', 'jump_pauses', 'advance_skips', 'halted', 'pid']
            print(' runtime:', {k: rt[k] for k in keys if k in rt})
            print(' health:', st.get('health_schedule'), '| equity:', st.get('equity'))
    print('wrote', outdir / 'clean_day_audit.json')
    return 0


if __name__ == '__main__':
    sys.exit(main())
