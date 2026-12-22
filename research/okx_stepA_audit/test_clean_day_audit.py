#!/usr/bin/env python3
"""Unit tests for clean_day_audit's seat-aware engine-pid detection (stdlib unittest; no live data, no network).

Run: python3 research/okx_stepA_audit/test_clean_day_audit.py -v

The tests stub the sibling record/journal auditors so the file runs in an isolated worktree, where the git-ignored
research/ tree is not populated. They reproduce the 12-21 defect (legacy whole-slice `detect_pid` picks the other
seat's pid) and pin the seat-aware resolution order: explicit --pids > status-file pid > latest pid in the seat's
`-- toyquant-live@<seat>.service` section > legacy whole-slice mode.
"""
from __future__ import annotations

import contextlib
import io
import json
import sys
import tempfile
import types
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

_PARSE_CALLS = []


def _install_audit_stubs():
    ra = types.ModuleType('record_audit')
    ra.OUT = None
    ra.audit = lambda seat, paths: ({}, [], {}, {}, {}, {})
    sys.modules['record_audit'] = ra
    ja = types.ModuleType('journal_audit')

    def parse(paths, seat, pids=None):
        _PARSE_CALLS.append((seat, sorted(pids or [])))
        return [], [], [], [('2026-12-21T00:00:00Z', 1, '[START] step=session')], [], [], [], {}

    def summarize(seat, heart, i1s, i2s, starts, shuts, gates, misc, tags):
        return {'seat': seat, 'heartbeats': 0, 'i1': 0, 'i2': 0, 'states': None, 'quote_age_ms': None}

    ja.parse = parse
    ja.summarize = summarize
    sys.modules['journal_audit'] = ja


_install_audit_stubs()
import clean_day_audit as C  # noqa: E402


def section(sec, name):
    return f'  2026-12-22T07:18:{sec:02d}.0000000Z -- {name}\n'


def jline(sec, inner, pid, tag, body=''):
    return f'  2026-12-22T07:18:{sec:02d}.1000000Z {inner} toyquant-test bash[{pid}]: [{tag}] {body}\n'


def up_journal():
    """A 12-21-shaped `--ops journal --seat up` slice: UP unit section holds two restarted pids (111 old, 333
    current); the trailing system-context section repeats NES pid 222 more often than any UP pid (the legacy bug)."""
    lines = [section(10, 'failed units now'), section(37, 'toyquant-live@up.service')]
    lines += [
        jline(38, 'Dec 21 00:01:00', 111, 'START', 'step=session'),
        jline(39, 'Dec 21 00:01:01', 111, 'HEARTBEAT', 'state=quoting quote_age_ms=10'),
        jline(40, 'Dec 21 00:01:02', 111, 'I1', 'price=0.05'),
        jline(44, 'Dec 21 11:48:44', 333, 'START', 'step=session'),
        jline(45, 'Dec 21 11:48:45', 333, 'HEARTBEAT', 'state=quoting quote_age_ms=20'),
        jline(46, 'Dec 21 11:48:46', 333, 'HEARTBEAT', 'state=quoting quote_age_ms=30'),
    ]
    lines.append(section(50, 'system context: any toyquant mention outside the unit journals, and package/restart agents'))
    for i in range(4):
        lines.append(jline(51, 'Dec 21 12:00:00', 222, 'HEARTBEAT', f'state=standby n={i}'))
        lines.append(jline(52, 'Dec 21 12:00:01', 222, 'I1', f'price=0.03 n={i}'))
    return ''.join(lines)


def nes_journal():
    """A `--ops journal --seat nes` slice: NES's unit section holds 222; the system context repeats UP pid 333."""
    lines = [section(37, 'toyquant-live@nes.service')]
    lines += [
        jline(38, 'Dec 21 00:00:00', 222, 'START', 'step=session'),
        jline(39, 'Dec 21 00:00:01', 222, 'HEARTBEAT', 'state=standby quote_age_ms=10'),
        jline(40, 'Dec 21 00:00:02', 222, 'I1', 'price=0.03'),
        section(50, 'system context: any toyquant mention outside the unit journals, and package/restart agents'),
        jline(51, 'Dec 21 12:00:00', 333, 'HEARTBEAT', 'state=quoting'),
        jline(52, 'Dec 21 12:00:01', 333, 'I1', 'price=0.04'),
        jline(53, 'Dec 21 12:00:02', 333, 'HEARTBEAT', 'state=quoting'),
        jline(54, 'Dec 21 12:00:03', 333, 'I1', 'price=0.04'),
    ]
    return ''.join(lines)


def up_status(pid=333, tail=True):
    lines = [
        section(24, 'seat up facts'),
        '  2026-12-22T07:24:24.8655414Z unit=toyquant-live@up\n',
        section(25, 'seat up runtime state vs its schedule'),
        '  2026-12-22T07:24:25.3020707Z health_schedule: OK at 07:24 regime=active\n',
        section(25, 'seat up runtime state'),
        f'  2026-12-22T07:24:25.3904961Z   pid={pid}\n',
        '  2026-12-22T07:24:25.3905258Z   halted=False\n',
    ]
    if tail:
        lines += [
            section(26, 'toyquant-live@up'),
            '  2026-12-22T07:24:26.0870792Z Dec 22 07:22:59 toyquant-test bash[333]: [I1] price=0.036\n',
            section(26, 'toyquant-live@nes'),
            '  2026-12-22T07:24:26.3442719Z Dec 22 07:21:43 toyquant-test bash[222]: [HEARTBEAT] state=standby\n',
        ]
    return ''.join(lines)


class ResolvePidsTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.jrn = self.dir / 'journal.log'
        self.sta = self.dir / 'status.log'

    def tearDown(self):
        self.tmp.cleanup()

    def write(self, journal, status=None):
        self.jrn.write_text(journal)
        if status is not None:
            self.sta.write_text(status)

    def test_legacy_detect_pid_reproduces_whole_slice_bug(self):
        # Before the fix the slice's most common pid was the other seat's (NES 222, like 1457279 on 12-21).
        self.write(up_journal())
        self.assertEqual(C.detect_pid(self.jrn), 222)

    def test_status_pid_wins_over_other_seat_and_restart(self):
        self.write(up_journal(), up_status(333))
        current, day, source = C.resolve_pids(self.jrn, 'up', self.sta)
        self.assertEqual(current, [333])
        self.assertEqual(day, [111, 333])
        self.assertEqual(source, 'status')

    def test_status_unavailable_uses_latest_pid_in_seat_unit_section(self):
        self.write(up_journal())
        current, day, source = C.resolve_pids(self.jrn, 'up', self.sta)  # status file missing
        self.assertEqual(current, [333])
        self.assertEqual(day, [111, 333])
        self.assertEqual(source, 'journal-unit')

    def test_no_unit_section_falls_back_to_legacy_mode(self):
        journal = (jline(51, 'Dec 21 12:00:00', 222, 'HEARTBEAT', 'state=standby')
                   + jline(52, 'Dec 21 12:00:01', 222, 'I1', 'price=0.03'))
        self.write(journal)
        current, day, source = C.resolve_pids(self.jrn, 'up', self.sta)
        self.assertEqual(current, [222])
        self.assertEqual(day, [222])
        self.assertEqual(source, 'journal-common')

    def test_explicit_pids_override_and_may_aggregate(self):
        self.write(up_journal(), up_status(333))
        current, day, source = C.resolve_pids(self.jrn, 'up', self.sta, explicit=[111, 333])
        self.assertEqual(current, [111, 333])
        self.assertEqual(day, [111, 333])
        self.assertEqual(source, 'explicit')

    def test_status_pid_absent_from_journal_falls_back_to_unit_section(self):
        # Runtime block names a pid the journal no longer has (and no tail lines), so the seat unit section decides.
        self.write(up_journal(), up_status(999, tail=False))
        current, day, source = C.resolve_pids(self.jrn, 'up', self.sta)
        self.assertEqual(current, [333])
        self.assertEqual(day, [111, 333])
        self.assertEqual(source, 'journal-unit')

    def test_restarted_status_file_uses_latest_pid(self):
        # A status log captured twice (two runtime blocks: 111 then 333) reports the later session as current.
        self.write(up_journal(), up_status(111, tail=False) + up_status(333, tail=False))
        current, day, source = C.resolve_pids(self.jrn, 'up', self.sta)
        self.assertEqual(current, [333])
        self.assertEqual(day, [111, 333])
        self.assertEqual(source, 'status')

    def test_journal_seat_pids_ignores_system_context(self):
        self.write(up_journal())
        self.assertEqual(set(C.journal_seat_pids(self.jrn, 'up')), {111, 333})

    def test_status_seat_pids_is_seat_scoped(self):
        self.write(up_journal(), up_status(333))
        self.assertEqual(C.status_seat_pids(self.sta, 'up'), [333])
        self.assertEqual(C.status_seat_pids(self.sta, 'nes'), [222])

    def test_nes_keeps_own_pid_when_up_lines_are_more_common(self):
        self.write(nes_journal())
        current, day, source = C.resolve_pids(self.jrn, 'nes', None)
        self.assertEqual(current, [222])
        self.assertEqual(day, [222])
        self.assertEqual(source, 'journal-unit')
        # with the NES status file (its tail carries 222), the status path agrees.
        self.sta.write_text(up_status(333))  # only `-- toyquant-live@nes` tail names 222
        current, day, source = C.resolve_pids(self.jrn, 'nes', self.sta)
        self.assertEqual(current, [222])
        self.assertEqual(source, 'status')

    def test_parse_pids_arg(self):
        self.assertEqual(C.parse_pids_arg(None), (None, {}))
        self.assertEqual(C.parse_pids_arg('111,333'), ([111, 333], {}))
        self.assertEqual(C.parse_pids_arg('up=111;nes=222'), (None, {'up': [111], 'nes': [222]}))


class MainOutputTest(unittest.TestCase):
    def test_main_reports_seat_pid_and_keeps_output_shape(self):
        with tempfile.TemporaryDirectory() as td:
            inputs = Path(td) / 'inputs'
            outroot = Path(td) / 'out'
            inputs.mkdir()
            stamp, label = '20261222T0709Z', 'toolfix'
            (inputs / f'{label}_{stamp}.journal_up.log').write_text(up_journal())
            (inputs / f'{label}_{stamp}.status_up.log').write_text(up_status(333))
            old = (C.D, C.OUTROOT, sys.argv, list(_PARSE_CALLS))
            _PARSE_CALLS.clear()
            C.D, C.OUTROOT = inputs, outroot
            sys.argv = ['clean_day_audit.py', '--label', label, '--stamp', stamp]
            buf = io.StringIO()
            try:
                with contextlib.redirect_stdout(buf):
                    rc = C.main()
            finally:
                C.D, C.OUTROOT, sys.argv = old[0], old[1], old[2]
            self.assertEqual(rc, 0)
            res = json.loads((outroot / f'{label}_{stamp}' / 'clean_day_audit.json').read_text())
            up = res['seats']['up']
            self.assertEqual(up['engine_pid_detected'], 333)
            self.assertEqual(up['engine_pids_audited'], [333])
            self.assertEqual(up['engine_pids_day'], [111, 333])
            self.assertEqual(up['engine_pid_source'], 'status')
            self.assertIn('auto-detected current pid 333', up['journal']['scope'])
            self.assertIn('source=status', up['journal']['scope'])
            self.assertIn('111,333', up['journal']['scope'])
            self.assertIn(('up', [333]), _PARSE_CALLS)
            # Same compact print shape as before: header + ` journal: beats=... I1=... states=... quote_age=...`.
            self.assertIn('=== up (stamp', buf.getvalue())
            self.assertIn(' journal: beats=0 I1=0 states=None quote_age=None', buf.getvalue())
            self.assertNotIn('journal', res['seats']['nes'])


if __name__ == '__main__':
    unittest.main(verbosity=2)
