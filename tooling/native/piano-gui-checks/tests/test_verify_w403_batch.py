# SPDX-License-Identifier: GPL-2.0-or-later
"""verify_w403_batch.py: every row on the simulated tablet, right and with faults. No tablet and no tablet lock is touched."""
from concurrent.futures import ThreadPoolExecutor
import contextlib
import io
import json
import os
import signal
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from unittest.mock import patch

TOOLS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOLS))
import verify_w403_batch as runner
import w403_mock_pad as mock

FEATURES = ['P1', 'P2', 'P4', 'P5', 'U1', 'U2', 'U3', 'U4', 'U5', 'U6']
REGRESSIONS = ['R1', 'R2', 'R3', 'R4']
# fault: {row: (status, a word of its reason)}. Every other row must stay PASS.
EXPECTED = {
    'sleepd-absent': {'P1': ('FAIL', 'not running')},
    'sleepd-job-down': {'P1': ('FAIL', 'LaunchDaemon')},
    'sleepd-ignores-assertions': {'P1': ('FAIL', 'does not block sleep')},
    'sleepd-reads-dark': {'P1': ('FAIL', 'read as off')},
    'rate-mismatch': {'P1': ('FAIL', 'runs 60 Hz')},
    'rate-unread': {'P1': ('VOID', 'refresh rate')},
    'wifi-off': {'P2': ('VOID', 'no link')},
    'wifi-loss': {'P2': ('FAIL', 'answered 31 of 40')},
    'wifi-stall': {'P2': ('FAIL', 'completions stall')},
    'wifi-restart': {'P2': ('FAIL', 'firmware restarted')},
    'video-software': {'P4': ('FAIL', 'not hardware')},
    'video-slow': {'P4': ('FAIL', 'under 60')},
    'video-errors': {'P4': ('FAIL', '46 of 48 frames')},
    'video-copies': {'P4': ('FAIL', 'pictures copied')},
    'video-leaks': {'P4': ('FAIL', 'leaked grew')},
    'no-core-count': {'P5': ('FAIL', 'gpu-core-count')},
    'photos-will-not-open': {'P5': ('FAIL', 'Photos does not open')},
    'preview-crash': {'P5': ('FAIL', 'new crash reports'), 'R2': ('FAIL', 'new crash reports')},
    'p5-cut-off': {'P5': ('VOID', 'cut off by its time limit')},
    'unlock-daemon-down': {'U1': ('FAIL', 'piano-unlockd is not running')},
    'unlock-check-absent': {'U1': ('FAIL', 'no way back')},
    'unlock-check-unknown': {'U1': ('FAIL', 'has no --check')},
    'unlock-check-fails': {'U1': ('FAIL', 'exits 1')},
    'unlock-check-writes': {'U1': ('FAIL', 'CHANGED the login rights')},
    'unsigned-PianoUnlock.bundle': {'U1': ('FAIL', 'not validly signed')},
    'osk-down': {'U2': ('FAIL', 'not running'), 'U3': ('FAIL', 'not running')},
    'osk-no-split': {'U2': ('FAIL', 'asked for split')},
    'osk-restarts': {'U2': ('FAIL', 'restarted at floating')},
    'helper-untrusted': {'U3': ('FAIL', 'Accessibility grant')},
    'helper-missing': {'U3': ('FAIL', 'no text selection helper')},
    'touch-mode-absent': {'U4': ('FAIL', 'is not there')},
    'touch-mode-stuck': {'U4': ('FAIL', 'asked for 1')},
    'trackpad-absent': {'U4': ('FAIL', 'no virtual trackpad')},
    'rotation-absent': {'U5': ('FAIL', 'is not there')},
    'rotation-ignored': {'U5': ('FAIL', 'swapped at no angle')},
    'rotation-inverted': {'U5': ('FAIL', 'swapped at 90 180')},
    'rotation-silent': {'U5': ('VOID', 'did not log')},
    'rotation-refuses-restore': {'R4': ('FAIL', 'rotation was')},
    'monitor-down': {'U6': ('FAIL', 'not running for the console user')},
    'monitor-at-login': {'U6': ('FAIL', 'outside the desktop session')},
    'onboarding-at-login': {'U6': ('FAIL', 'login window job')},
    'unsigned-PianoMonitor.app': {'U6': ('FAIL', 'not validly signed')},
    'controls-inconsistent': {'U6': ('FAIL', 'not consistent')},
    'monitor-old': {'U6': ('FAIL', 'has no control centre')},
    'unlock-socket-elsewhere': {'U6': ('FAIL', 'unknown unlock socket')},
    'popup': {'U6': ('FAIL', 'shows a dialog (base, U6, end)')},
    'cpu-lost': {'R1': ('FAIL', '7 of 8')},
    'panic': {'R2': ('FAIL', '1 panic reports')},
    'gpu-recovery': {'R3': ('FAIL', '1 GPU recoveries')},
    'gpu-fault': {'R3': ('FAIL', '1 SMMU faults')},
}


def run_mock(*faults):
    pad = mock.MockPad(faults)
    try:
        steps, notes, _ = runner.collect(pad)
        return {row['row']: row for row in runner.grade(steps, notes)}, steps, notes
    finally:
        pad.close()


def cli(*args):
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        code = runner.main(list(args))
    return code, out.getvalue()


class Rows(unittest.TestCase):
    def test_all_rows_pass(self):
        rows, steps, notes = run_mock()
        self.assertEqual(list(rows), FEATURES + REGRESSIONS)
        self.assertEqual({k: r['detail'] for k, r in rows.items() if r['status'] != 'PASS'}, {})
        self.assertEqual(notes, {})
        text = '\n'.join(s for sections in steps.values() for s in sections.values())
        for sign in ('command not found', 'No such file', 'not simulated', 'illegal', "Can't parse"):
            self.assertNotIn(sign, text)

    def test_every_fault_turns_its_row_and_no_other(self):
        self.assertEqual(set(EXPECTED) | {'silent', 'slow'}, set(mock.FAULTS))
        self.assertLessEqual(set(FEATURES + REGRESSIONS), {row for want in EXPECTED.values() for row in want})
        with ThreadPoolExecutor(min(8, os.cpu_count() or 2)) as pool:
            results = dict(zip(EXPECTED, pool.map(lambda f: run_mock(f)[0], EXPECTED)))
        for name, want in EXPECTED.items():
            with self.subTest(fault=name):
                rows = results[name]
                self.assertEqual({k: r['status'] for k, r in rows.items() if r['status'] != 'PASS'}, {k: v[0] for k, v in want.items()},
                                 {k: r['detail'] for k, r in rows.items() if r['status'] != 'PASS'})
                for row, (_, reason) in want.items():
                    self.assertIn(reason, rows[row]['detail'])

    def test_a_silent_tablet_is_void_everywhere(self):
        rows, _, notes = run_mock('silent')
        self.assertEqual({r['status'] for r in rows.values()}, {'VOID'})
        self.assertIn('255', notes['base'])

    def test_restore_script_without_check_is_never_run(self):
        pad = mock.MockPad(['unlock-check-unknown'])
        try:
            before = (pad.root / 'mock/rights/system.login.console').read_text()
            pad.step('U1', 20)
            self.assertEqual((pad.root / 'mock/rights/system.login.console').read_text(), before)
        finally:
            pad.close()

    def test_apps_opened_here_are_closed_and_the_owners_stay(self):
        pad = mock.MockPad()
        try:
            pad.write('mock/proc/Photos', f'{mock.PID_BASE + 300}\n')
            pad.step('P5', 30)
            self.assertTrue((pad.root / 'mock/proc/Photos').exists())
            self.assertEqual(sorted(Path(p).name for p in (pad.root / 'mock/killed').read_text().splitlines()), ['Preview', 'QuickTime Player'])
        finally:
            pad.close()

    def test_cleanup_spares_a_replacement_app_and_unrelated_clip(self):
        pad = mock.MockPad()
        self.addCleanup(pad.close)
        replacement = str(mock.PID_BASE + 800)
        script = runner.SCRIPTS['P5'].replace('sleep 5', f'echo {replacement} > "$MOCK/proc/Photos"')
        with patch.dict(runner.SCRIPTS, P5=script):
            result = runner.parse_sections(pad.step('P5', 30)[1])
        self.assertEqual(result['alive_Photos'], 'restarted')
        self.assertEqual((pad.root / 'mock/proc/Photos').read_text().strip(), replacement)
        pad.put_clips(5)
        unrelated = pad.root / runner.CONTRACT['CLIPS'].lstrip('/') / 'unrelated.mp4'
        unrelated.write_text('keep')
        pad.step('end', 14)
        self.assertEqual(unrelated.read_text(), 'keep')

    def test_the_keyboard_goes_back_to_the_mode_it_had(self):
        pad = mock.MockPad()
        try:
            pad.write('mock/defaults/com.unixnu.inputmethod.touchkeyboard/split', '1\n')
            sections = [runner.parse_sections(pad.step(step, 20)[1]) for step in ('base', 'U2', 'end')]
            self.assertEqual([sections[0]['osk_mode'], sections[1]['mode_floating'], sections[2]['osk_mode']], ['split', 'floating', 'split'])
        finally:
            pad.close()

    def test_clips_are_removed(self):
        pad = mock.MockPad()
        try:
            folder = pad.root / runner.CONTRACT['CLIPS'].lstrip('/')
            pad.put_clips(5)
            self.assertEqual(len(list(folder.iterdir())), len(runner.CLIPS))
            pad.step('end', 14)
            self.assertFalse(folder.exists())
        finally:
            pad.close()


class Variations(unittest.TestCase):
    def test_other_install_layout_and_output_formats(self):
        pad = mock.MockPad()
        self.addCleanup(pad.close)
        for key, dest in [('POWER_SETTINGS', 'usr/local/bin'), ('VDEC', 'usr/local/libexec'),
                          ('SLEEPD', 'usr/local/bin'), ('OSK_APP', 'Applications'), ('MONITOR_APP', 'Applications/Utilities'),
                          ('UNLOCK_CHECK', 'usr/local/libexec')]:
            original = pad.root / runner.CONTRACT[key].lstrip('/')
            folder = pad.root / dest
            folder.mkdir(exist_ok=True)
            original.rename(folder / original.name)
        pad.write('mock/displays', 'Refresh Rate:   120 Hz\n')
        pad.write('mock/launchctl/com.unixnu.piano-sleepd', ' state:  Running (active)\n')
        pad.write('mock/ps', ' 501 PianoMonitor \n')
        pad.write('Applications/Utilities/PianoMonitor.app/Contents/MacOS/PianoMonitor',
                  'PianoControlCentreView OnboardingView /var/run/com.unixnu.piano-unlock.sock')
        pad.write('mock/sysctl/machdep.piano_touch_native', 'driver=X, published : 1, errors 0; another=42\n')
        pad.write('mock/sysctl/machdep.piano_touch_mode', 'machdep.piano_touch_mode: 1 (trackpad)\n')
        pad.write('mock/sysctl/machdep.piano_input_rotation', '90 degrees\n')
        pad.write('mock/sysctl/machdep.piano_gpu_recovery', 'extra=9; recoveries : 0, other=on\n')
        pad.write('mock/sysctl/machdep.piano_wifi_tx_stats',
                  'unrelated=4; submitted : 1000, completed 999\tinvalid = 0 en0_full=0 en0_down:0 queue_depth = 0')
        pad.write('mock/sysctl/machdep.piano_video_direct_state',
                  'unknown=4, direct = 0, copied:0; tlb_failures 0 leaked: 0 refused-memory=0')
        steps, notes, _ = runner.collect(pad)
        self.assertEqual([r for r in runner.grade(steps, notes) if r['status'] != 'PASS'], [])

    def test_unreadable_mode_never_triggers_writes(self):
        pad = mock.MockPad()
        self.addCleanup(pad.close)
        for step, key in [('U4', 'TOUCH_MODE'), ('U5', 'INPUT_ROTATION')]:
            path = 'mock/sysctl/' + runner.CONTRACT[key]
            pad.write(path, 'unknown\n')
            sections = runner.parse_sections(pad.step(step, 12)[1])
            self.assertFalse(any(k.startswith('set') for k in sections))
            self.assertEqual((pad.root / path).read_text(), 'unknown\n')

    def test_partial_evidence_neither_crashes_nor_hides_faults(self):
        section = runner.Section
        state = section('direct 0 copied 0 tlb-failures 0 leaked 0')
        video = {'state_start': state}
        for i, name in enumerate(runner.CLIPS, 1):
            video[f'state_{name}'] = section(f'direct={48*i}, copied:0 tlb_failures=0 leaked=0')
            video[f'clip_{name}'] = section('hw:1 submitted 48 extra=ok frames=48 dropped 0 submit_errors 0 '
                                            'errors 0 first-frame: 90 ms wall=0.43 s')
        end = {'gpu_log': section('lines:1 faults=0 refused 0'), 'recovery': section('recoveries=0')}
        def grade():
            return {r['row']: r['status'] for r in runner.grade({'P4': video, 'end': end})}
        self.assertEqual(grade()['P4'], 'PASS')
        self.assertEqual(grade()['R3'], 'PASS')
        video['state_h264-1080'] = section('unknown')
        video['clip_hevc-1080'] = section('wall .. s')
        end['gpu_log'] = section('lines 1')
        self.assertEqual(grade()['P4'], 'VOID')
        self.assertEqual(grade()['R3'], 'VOID')
        video['state_hevc10-4k60'] = section('leaked=1')
        end['gpu_log'] = section('lines 1 faults 2')
        self.assertEqual(grade()['P4'], 'FAIL')
        self.assertEqual(grade()['R3'], 'FAIL')

    def test_missing_subcheck_tools_are_unmeasured(self):
        pad = mock.MockPad()
        self.addCleanup(pad.close)
        for key in ('VDEC', 'POWER_SETTINGS', 'SLEEPD'):
            (pad.root / runner.CONTRACT[key].lstrip('/')).unlink()
        steps = {step: runner.parse_sections(pad.step(step, 20)[1]) for step in ('P1', 'P4', 'U6')}
        statuses = {r['row']: r['status'] for r in runner.grade(steps)}
        for step in steps:
            self.assertEqual(statuses[step], 'VOID', step)


class LaneClock:
    """Simulated seconds. Each lane of collect() has a time of its own, from the main thread's when the lanes start; the main thread,
    which joins them, reads the latest. The host's speed is not in it. A lane waits for the others at its first reading, so lanes
    that do not run at the same time fail here (BrokenBarrierError) and are not counted as if they did."""
    def __init__(self, lanes):
        self.main, self.guard = threading.current_thread(), threading.Lock()
        self.times, self.together = {self.main: 0.0}, threading.Barrier(lanes, timeout=60)

    def __call__(self):
        me = threading.current_thread()
        if me is self.main:
            with self.guard:
                self.times[me] = max(self.times.values())
        elif me not in self.times:
            with self.guard:
                self.times[me] = self.times[self.main]
            self.together.wait()
        return self.times[me]

    def sleep(self, seconds):
        self.times[threading.current_thread()] += seconds


class Limits(unittest.TestCase):
    def test_a_script_cut_off_in_trackpad_mode_puts_direct_touch_back(self):
        pad = mock.MockPad(['slow'])      # each nap takes 3 s: the limit of 4 s falls into mode 1
        try:
            code, text = pad.step('U4', 8)
            sections = runner.parse_sections(text)
            self.assertEqual(code, 124)
            self.assertIn('set2', sections)
            self.assertNotIn('set3', sections)
            self.assertEqual((pad.root / 'mock/sysctl/machdep.piano_touch_mode').read_text(), '0\n')
        finally:
            pad.close()

    def test_a_tablet_that_hangs_everywhere_stays_in_the_budget(self):
        # Real sleeps at 1/50 used to stand here: they counted 100 ms of a busy runner as 5 s (120.197 s in CI, 2026-12-31).
        clock, order = LaneClock(len(runner.LANES)), []

        class Hanging:
            def step(self, name, timeout):
                order.append(name)
                if name == 'base':
                    return 0, '@@console\n501\n@@rc console 0\n'
                clock.sleep(timeout)
                return None, ''

            def put_clips(self, timeout):
                return True

        steps, notes, _ = runner.collect(Hanging(), clock=clock)
        self.assertLessEqual(clock(), runner.BUDGET_S)
        self.assertGreater(clock(), max(runner.LIMITS.values()))   # the hanging steps were counted
        self.assertEqual(order[-1], 'end')
        self.assertEqual(notes['U6'], 'no time left')
        self.assertEqual({r['status'] for r in runner.grade(steps, notes)}, {'VOID'})

    def test_missing_fixture_does_not_abort_the_other_rows(self):
        with patch.object(runner, 'SshPad') as transport:
            pad = transport.return_value
            pad.step.return_value = (0, '@@console\n501\n@@rc console 0\n')
            pad.put_clips.side_effect = FileNotFoundError('private fixture path')
            steps, notes, _ = runner.collect(pad)
        self.assertIn('U6', steps)
        self.assertEqual(notes, {'P4': 'the clips did not reach the tablet'})

    def test_a_section_without_its_status_is_no_evidence(self):
        sections = runner.parse_sections('noise\n@@one\nyes\n\n@@rc one 0\n@@two\nhalf an ans')
        self.assertEqual((dict(sections), sections['one'].rc), ({'one': 'yes'}, 0))

    def test_scripts_are_valid_bash(self):
        for step in runner.SCRIPTS:
            check = subprocess.run(['bash', '-n'], input=runner.script_for(step, 9), text=True, stderr=subprocess.PIPE)
            self.assertEqual((check.returncode, check.stderr), (0, ''), step)

    def test_scripts_keep_the_tablet_rules(self):
        prohibited = r'\brm\s+(-\w*r|--recursive)|\b(pkill|killall|osascript|spindump|sample|sysdiagnose|ktrace)\b'
        for step in runner.SCRIPTS:
            self.assertNotRegex(runner.script_for(step, 9), prohibited, step)
        self.assertNotRegex(mock.STANDIN, prohibited)


class CommandLine(unittest.TestCase):
    def test_mock_result_file_and_exit_codes(self):
        with tempfile.TemporaryDirectory() as top:
            code, out = cli('--mock', '--out', f'{top}/run')
            self.assertEqual(code, 0, out)
            self.assertRegex(out, r'(?m)^W403 PASS on the simulated tablet: 14 PASS, 0 FAIL, 0 VOID in \d+ s$')
            kept = json.loads(Path(top, 'run/result.json').read_text())
            self.assertEqual((kept['verdict'], kept['mock'], len(kept['rows'])), ('PASS', True, 14))
        self.assertEqual(cli('--mock', '--fault', 'wifi-off')[0], 3)
        self.assertEqual(cli('--mock', '--fault', 'wifi-off', '--fault', 'osk-down')[0], 1)

    def test_private_output_stays_in_memory(self):
        _, steps, notes = run_mock()
        private = ['SN-HIDDEN1234', 'desk-aB3F', 'aB3F', '192.0.2.77', '2001:db8::42',
                   ':'.join(['ab', '12'] * 3), 'Hidden Network']
        noise = 'serial=' + ' '.join(private[:-1]) + ' SSID=' + private[-1]
        section = runner.Section
        steps['P1']['check'] = section(steps['P1']['check'].replace('grace_seconds=15', 'grace_seconds=' + noise))
        steps['P2']['ps'] = section(noise)
        steps['base'][noise] = section(noise)
        steps['end']['reports'] = section('folder\nreport Preview-' + noise + '.ips\nreport PianoTouchKeyboard-' + noise + '.ips')
        steps['end']['cpus'] = steps['end']['rotation'] = section(noise)
        steps['U2']['mode_split'] = steps['U4']['get1'] = steps['U5']['get90'] = section(noise)
        steps['U3']['native'] = section('published=1 errors=' + noise)
        steps['U6']['login_agents'] = steps['U6']['sockets'] = section('unknown ' + noise)
        with tempfile.TemporaryDirectory() as top, patch.object(runner, 'collect', return_value=(steps, notes, {})):
            code, out = cli('--mock', '--out', f'{top}/run')
            self.assertEqual(code, 1)
            for text in (out, Path(top, 'run/result.json').read_text(), Path(top, 'run/result.md').read_text()):
                self.assertIn('new crash reports', text)
                for token in private:
                    self.assertNotIn(token, text)

    def refuse(self, *args, env=None):
        err = io.StringIO()
        with patch.dict(os.environ, env or {}), patch.object(runner, 'SshPad', side_effect=AssertionError('contacted')), \
                contextlib.redirect_stderr(err), self.assertRaises(SystemExit) as stop:
            runner.main(list(args))
        self.assertEqual(stop.exception.code, 2)
        return err.getvalue()

    def test_refusals_before_anything_is_contacted(self):
        self.assertIn('host-only', self.refuse('--pad', 'pad1', env={'PIANO_TEST_NO_REAL_DEVICE': '1'}))
        self.assertIn('needs --mock', self.refuse('--pad', 'pad1', '--fault', 'popup'))
        self.assertIn('unknown fault', self.refuse('--mock', '--fault', 'nonsense'))
        self.assertIn('PIPE_SECRET', self.refuse('--pad', 'pad1', env={'PIPE_SECRET': '', 'PIANO_TEST_NO_REAL_DEVICE': ''}))

    def test_lock_lifetime(self):
        with tempfile.TemporaryDirectory() as top, patch.object(runner, 'LOCK_ROOT', Path(top)), \
                patch.dict(os.environ, PIPE_SECRET=__file__, PIANO_TEST_NO_REAL_DEVICE=''), patch.object(runner, 'SshPad') as transport:
            lock = Path(top, 'pad1.lock')
            owner = lock / 'owner'

            def interrupt(pad):
                self.assertIn(f'PID {os.getpid()}', owner.read_text())
                os.kill(os.getpid(), signal.SIGINT)

            with patch.object(runner, 'collect', side_effect=interrupt), self.assertRaises(KeyboardInterrupt):
                cli('--pad', 'pad1')
            transport.return_value.close.assert_called_once()
            self.assertFalse(lock.exists())
            transport.side_effect = RuntimeError('setup')
            with self.assertRaises(RuntimeError):
                cli('--pad', 'pad1')
            self.assertFalse(lock.exists())
            transport.side_effect = None
            with patch.object(runner, 'collect', return_value=({}, {}, {})):
                cli('--pad', 'pad1')
                self.assertFalse(lock.exists())
                self.assertIn('not held', self.refuse('--pad', 'pad1', '--assume-locked'))
                lock.mkdir()
                cli('--pad', 'pad1', '--assume-locked')
                self.assertEqual(list(lock.iterdir()), [])
                owner.write_text('other batch\n')
                self.assertIn('already held', self.refuse('--pad', 'pad1'))
                self.assertIn('does not match', self.refuse('--pad', 'pad1', '--lock-owner', 'someone else'))
                cli('--pad', 'pad1', '--lock-owner', 'other batch')
                self.assertEqual(owner.read_text(), 'other batch\n')

    def test_interrupted_acquisition_and_replaced_lock(self):
        with tempfile.TemporaryDirectory() as top:
            lock = Path(top, 'pad2.lock')
            mkdir = Path.mkdir

            def interrupted(path):
                mkdir(path)
                os.kill(os.getpid(), signal.SIGINT)

            with patch.object(Path, 'mkdir', interrupted), self.assertRaises(KeyboardInterrupt), runner.pad_lock(lock):
                self.fail('pending interrupt was lost')
            self.assertFalse(lock.exists())
            with patch.object(Path, 'write_text', side_effect=OSError), self.assertRaises(OSError), runner.pad_lock(lock):
                self.fail('lock acquisition should fail')
            self.assertFalse(lock.exists())
            with runner.pad_lock(lock):
                lock.rename(Path(top, 'old'))
                lock.mkdir()
                (lock / 'owner').write_text('new batch')
            self.assertEqual((lock / 'owner').read_text(), 'new batch')


class Transport(unittest.TestCase):
    """SshPad with an ssh helper that runs the command here; the script is a harmless one."""
    def setUp(self):
        top = tempfile.TemporaryDirectory()
        self.addCleanup(top.cleanup)
        self.top = Path(top.name)
        (self.top / 'secret').write_text('not-a-password\n')
        for name, text in {'sudo': 'read -r word; echo "$word" > "$TOP/word"; shift 3; exec "$@"',
                           'pssh': 'printf "%s\\n" "$@" > "$TOP/args"; shift 7; PATH="$TOP:$PATH" exec /bin/bash -c "$1"'}.items():
            (self.top / name).write_text(f'#!/bin/bash\nTOP={self.top}\n{text}\n')
            (self.top / name).chmod(0o755)
        self.pad = runner.SshPad('padX', str(self.top / 'pssh'), str(self.top / 'secret'))

    def test_script_arrives_and_the_password_only_on_stdin(self):
        with patch.dict(runner.SCRIPTS, {'U3': "sec one printf '%s' \"it's\"\nsec two cat\n"}):
            code, text = self.pad.step('U3', 10)
        self.assertEqual((code, runner.parse_sections(text)), (0, {'one': "it's", 'two': ''}))
        self.assertEqual((self.top / 'word').read_text(), 'not-a-password\n')
        self.assertNotIn('not-a-password', (self.top / 'args').read_text() + text)

    def test_interrupt_stops_the_helper_before_releasing_the_lock(self):
        with patch.object(runner.subprocess, 'Popen') as popen, patch.object(self.pad, '_kill') as stop:
            child = popen.return_value
            child.communicate.side_effect = KeyboardInterrupt
            with self.assertRaises(KeyboardInterrupt):
                self.pad.step('base', 10)
            stop.assert_called_once_with(child)
            child.wait.assert_called_once()
            self.assertFalse(self.pad.children)

    def test_a_dead_connection_is_given_up(self):
        (self.top / 'pssh').write_text('#!/bin/bash\nsleep 30 & sleep 30\n')
        began = time.monotonic()
        self.assertEqual(self.pad.step('U3', 1), (None, ''))
        self.assertLess(time.monotonic() - began, 5)
        self.pad.close()
        self.assertEqual(self.pad.step('U3', 1), (None, ''))


if __name__ == '__main__':
    unittest.main()
