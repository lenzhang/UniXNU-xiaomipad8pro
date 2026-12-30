#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
# Origin: yzddmr6/onepluspad-2pro-macos tests/image/test_state_reporter.py (see UPSTREAM).
"""Offline fixtures. Pass --caller PATH for test_task.c linked with PianoHelper."""
import json
import os
from pathlib import Path
import re
import sys
import subprocess
import tempfile
import unittest

SCRIPT = Path(__file__).with_name('piano-state.pl')
CALLER = []
if sys.argv[1:2] == ['--caller']:
    CALLER = [str(Path(sys.argv[2]).resolve())]
    del sys.argv[1:3]

BOOT_TIME = 1_700_000_000


def make_crash_ips(proc_name, exc_type='EXC_BAD_ACCESS', signal='SIGSEGV', bug_type='309'):
    header = {
        'app_name': proc_name,
        'bug_type': bug_type,
        'timestamp': '2026-12-13 00:00:00.00 +0000',
    }
    body = {
        'procName': proc_name,
        'faultingThread': 0,
        'exception': {'type': exc_type, 'signal': signal, 'codes': 'KERN_INVALID_ADDRESS'},
        'termination': {'namespace': 'SIGNAL', 'code': 11, 'indicator': 'Segmentation fault'},
        'threads': [{'triggered': True, 'frames': [{'imageIndex': 0, 'imageOffset': 16, 'symbol': 'main', 'symbolLocation': 4}]}],
        'usedImages': [{'name': proc_name}],
    }
    return json.dumps(header) + '\n' + json.dumps(body) + '\n'


def make_jetsam_ips(bug_type='298'):
    header = {
        'bug_type': bug_type,
        'timestamp': '2026-12-13 00:00:00.00 +0000',
        'os_version': 'macOS 27.3',
    }
    body = {
        'memoryStatus': {'memoryPages': {'free': 1024}},
        'processes': [{'name': 'Example', 'rpages': 100}],
    }
    return json.dumps(header) + '\n' + json.dumps(body) + '\n'


def write_with_mtime(path, text, mtime):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding='utf-8')
    os.utime(path, (mtime, mtime))


def rewrite_script(stub, root, console_path):
    text = SCRIPT.read_text(encoding='utf-8')
    text = text.replace('clock_gettime(CLOCK_MONOTONIC)', '($::clock // 0)')
    sleep_stmt = 'sleep($next - $now);'
    assert sleep_stmt in text, 'sleep statement not found in piano-state.pl'
    text = text.replace(
        sleep_stmt,
        'die "wrong poll interval" unless $next - $now == 15; $::clock = $next; '
        'exit 75 if ++$::test_pass >= $ENV{STUB_MAX_PASSES};',
        1,
    )

    # Count actual parser entries and check the monotonic sleep request without waiting.
    text = text.replace('sub read_report {', """sub read_report {
        open(my $seen, '>>', "$ENV{STUB_ROOT}/opens") or die;
        print {$seen} "$_[0]\\n";
        close $seen;""")
    mapping = [
        ('/dev/console', str(console_path)),
        ('/usr/sbin/sysctl', str(stub / 'sysctl')),
        ('/bin/ps', str(stub / 'ps')),
        ('/usr/bin/log', str(stub / 'log')),
        ('/Users/*/Library/Logs/DiagnosticReports', str(root / 'users/*/diag')),
        ('/Library/Logs/DiagnosticReports', str(root / 'lib-diag')),
        ('/Library/Logs/PianoLastConsole.log', str(root / 'last-console')),
        ('/private/var/db', str(root / 'db')),
        ('/private/var/mobile/Library/Logs/CrashReporter', str(root / 'mobile-crash')),
    ]
    for old, new in mapping:
        assert old in text, old
        text = text.replace(old, new)
    return text


def run_reporter(root, ps_script, boot_time=BOOT_TIME, max_passes=5):
    stub = root / 'stub'
    stub.mkdir(parents=True, exist_ok=True)
    for sub in ('lib-diag', 'db', 'users/tester/diag'):
        (root / sub).mkdir(parents=True, exist_ok=True)
    console = root / 'console.log'
    console.touch()

    sysctl_body = f'''#!/bin/sh
echo "$*" >> "$STUB_ROOT/queries"
case "$2" in
    machdep.piano_last_halt) cat "$STUB_ROOT/halt" 2>/dev/null; exit $? ;;
    machdep.piano_last_console_tail) cat "$STUB_ROOT/tail" 2>/dev/null; exit $? ;;
    machdep.piano_boot_guard) echo "armed; holders guard"; exit 0 ;;
esac
if [ "$1" = "-n" ] && [ "$2" = "kern.boottime" ]; then
    bt={boot_time}
    [ -f "$STUB_ROOT/boot_time" ] && read -r bt < "$STUB_ROOT/boot_time"
    printf '{{ sec = %s, usec = 0 }} Thu Jan  1 00:00:00 1970\\n' "$bt"
    exit 0
fi
echo "kern.maxvnodes: 1000"
'''
    (stub / 'sysctl').write_text(sysctl_body, encoding='utf-8')
    (stub / 'sysctl').chmod(0o755)
    (stub / 'ps').write_text('#!/bin/sh\n' + ps_script + '\n', encoding='utf-8')
    (stub / 'ps').chmod(0o755)
    (stub / 'log').write_text('#!/bin/sh\necho "stub windowserver exit log"\n', encoding='utf-8')
    (stub / 'log').chmod(0o755)

    script = root / 'piano-state.pl'
    script.write_text(rewrite_script(stub, root, console), encoding='utf-8')
    script.chmod(0o755)
    env = {
        'PATH': '/usr/bin:/bin:/usr/sbin:/sbin',
        'LC_ALL': 'C',
        'STUB_MAX_PASSES': str(max_passes),
        'STUB_ROOT': str(root),
    }
    proc = subprocess.run([*CALLER, str(script)], cwd=root, env=env,
                          capture_output=True, text=True, timeout=15)
    return proc.returncode, proc.stderr, console.read_text(encoding='utf-8')


HEALTHY_PS = '''
cat <<'EOF'
  207 /System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer
  194 /System/Library/CoreServices/loginwindow.app/Contents/MacOS/loginwindow
  491 /System/Library/CoreServices/Dock.app/Contents/MacOS/Dock
  500 /System/Library/CoreServices/Finder.app/Contents/MacOS/Finder
  499 /System/Library/CoreServices/SystemUIServer.app/Contents/MacOS/SystemUIServer
EOF
'''


class StateReporterTests(unittest.TestCase):
    def test_last_console_is_kept_for_a_problem_report(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / 'elsewhere').write_text('untouched')
            (root / 'last-console').symlink_to(root / 'elsewhere')
            (root / 'tail').write_text('== PANIC of the previous boot, 532 ms after its start ==\npanic(cpu 0)\n')
            rc, err, _ = run_reporter(root, HEALTHY_PS)
            self.assertEqual(rc, 0, err)
            copy = root / 'last-console'
            self.assertFalse(copy.is_symlink())
            self.assertEqual(copy.read_text(), '== PANIC of the previous boot, 532 ms after its start ==\npanic(cpu 0)\n')
            self.assertEqual(copy.stat().st_mode & 0o777, 0o640)
            self.assertEqual((root / 'elsewhere').read_text(), 'untouched')
            # A boot whose kernel kept nothing leaves no older boot's text behind.
            (root / 'tail').unlink()
            run_reporter(root, HEALTHY_PS)
            self.assertFalse(copy.exists())

    def test_settles_after_single_boot_crash_when_desktop_is_healthy(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            write_with_mtime(
                root / 'users/tester/diag/mediaanalysisd-2026-12-13-01.ips',
                make_crash_ips('mediaanalysisd', exc_type='EXC_CRASH', signal='SIGABRT'),
                BOOT_TIME + 5,
            )
            # Duplicate crash for an already-reported app_name skips body decode and does not block settling.
            write_with_mtime(
                root / 'users/tester/diag/mediaanalysisd-2026-12-13-02.ips',
                json.dumps({'app_name': 'mediaanalysisd', 'bug_type': '309'}) + '\n{not-decoded\n',
                BOOT_TIME + 6,
            )
            rc, err, out = run_reporter(root, HEALTHY_PS, max_passes=8)
            self.assertEqual(rc, 0, err)
            self.assertEqual(out.count('PIANO-CRASH process=mediaanalysisd'), 1)
            self.assertIn('PIANO-STATE settled', out)
            # Pass 1 reports crash (resets healthy_passes), passes 2 and 3 settle.
            self.assertEqual(len(re.findall(r'^PIANO-STATE uptime_s=', out, re.M)), 3)

    def test_non_crash_ips_is_cached_and_not_reparsed(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            jetsam = root / 'lib-diag/Retired/JetsamEvent-2026-12-13.ips'
            other = root / 'lib-diag/CustomMetric-2026-12-13.ips'
            # Put an invalid body after a non-309 header to verify body decoding is skipped too.
            write_with_mtime(
                jetsam,
                json.dumps({'bug_type': '298', 'timestamp': '2026-12-13 00:00:00.00 +0000'}) + '\n{not-decoded\n',
                BOOT_TIME + 5,
            )
            write_with_mtime(
                other,
                json.dumps({'event': 'metric', 'value': 1}) + '\n',
                BOOT_TIME + 5,
            )
            # On pass 2, replace both files with crash reports: if pass 1 cached them, neither is re-read.
            crash_payload = make_crash_ips('ShouldNotReparse')
            swap_ps = f'''
count_file="$STUB_ROOT/ps_count"
n=$(cat "$count_file" 2>/dev/null || echo 0)
n=$((n + 1))
echo "$n" > "$count_file"
if [ "$n" -eq 2 ]; then
    cat <<'CRASH' > "{jetsam}"
{crash_payload}CRASH
    cat <<'CRASH' > "{other}"
{crash_payload}CRASH
fi
{HEALTHY_PS}
'''
            rc, err, out = run_reporter(root, swap_ps, max_passes=3)
            self.assertEqual(rc, 0, err)
            self.assertNotIn('ShouldNotReparse', out)
            self.assertEqual(len((root / 'opens').read_text().splitlines()), 2)
            self.assertIn('PIANO-STATE settled', out)

    def test_incomplete_crash_report_retried_when_finished(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            report = root / 'lib-diag/PendingApp-2026-12-13.ips'
            header_only = json.dumps({'app_name': 'PendingApp', 'bug_type': '309'}) + '\n{"procName":'
            write_with_mtime(report, header_only, BOOT_TIME + 5)
            full_report = make_crash_ips('PendingApp')
            ps_script = f'''
count_file="$STUB_ROOT/ps_count"
n=$(cat "$count_file" 2>/dev/null || echo 0)
n=$((n + 1))
echo "$n" > "$count_file"
if [ "$n" -eq 2 ]; then
    cat <<'CRASH' > "{report}"
{full_report}CRASH
fi
{HEALTHY_PS}
'''
            rc, err, out = run_reporter(root, ps_script, max_passes=5)
            self.assertEqual(rc, 0, err)
            self.assertEqual(out.count('PIANO-CRASH process=PendingApp'), 1)

    def test_static_malformed_ips_stops_retrying_after_unchanged_pass(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            broken = root / 'lib-diag/Corrupt-2026-12-13.ips'
            write_with_mtime(broken, 'not json at all\n', BOOT_TIME + 5)
            crash_payload = make_crash_ips('CorruptAfterGiveUp')
            # Pass 1: incomplete (record stamp). Pass 2: unchanged stamp -> mark read.
            # Pass 3: overwrite with crash -> must NOT be re-opened.
            ps_script = f'''
count_file="$STUB_ROOT/ps_count"
n=$(cat "$count_file" 2>/dev/null || echo 0)
n=$((n + 1))
echo "$n" > "$count_file"
if [ "$n" -eq 3 ]; then
    cat <<'CRASH' > "{broken}"
{crash_payload}CRASH
fi
{HEALTHY_PS}
'''
            rc, err, out = run_reporter(root, ps_script, max_passes=4)
            self.assertEqual(rc, 0, err)
            self.assertNotIn('CorruptAfterGiveUp', out)
            self.assertEqual(len((root / 'opens').read_text().splitlines()), 2)
            self.assertEqual(out.count('PIANO-STATE uptime_s='), 3)
            self.assertIn('PIANO-STATE settled', out)

    def test_pre_boot_reports_ignored_and_do_not_suppress_current_boot(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            old_ws = root / 'lib-diag/Retired/WindowServer-old.ips'
            new_ws = root / 'lib-diag/WindowServer-new.ips'
            write_with_mtime(old_ws, make_crash_ips('WindowServer', signal='SIGABRT'), BOOT_TIME - 3600)
            write_with_mtime(new_ws, make_crash_ips('WindowServer', signal='SIGBUS'), BOOT_TIME + 10)
            rc, err, out = run_reporter(root, HEALTHY_PS, max_passes=5)
            self.assertEqual(rc, 0, err)
            self.assertNotIn('signal=SIGABRT', out)
            self.assertIn('PIANO-CRASH process=WindowServer', out)
            self.assertIn('signal=SIGBUS', out)

    def test_pre_boot_only_reports_still_settle_in_two_passes(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            write_with_mtime(
                root / 'lib-diag/Retired/WindowServer-old.ips',
                make_crash_ips('WindowServer'),
                BOOT_TIME - 600,
            )
            write_with_mtime(
                root / 'lib-diag/Retired/JetsamEvent-old.ips',
                make_jetsam_ips(),
                BOOT_TIME - 600,
            )
            rc, err, out = run_reporter(root, HEALTHY_PS, max_passes=6)
            self.assertEqual(rc, 0, err)
            self.assertNotIn('PIANO-CRASH', out)
            self.assertFalse((root / 'opens').exists())
            self.assertIn('PIANO-STATE settled', out)
            self.assertEqual(len(re.findall(r'^PIANO-STATE uptime_s=', out, re.M)), 2)

    def test_does_not_settle_while_windowserver_keeps_exiting_past_three(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            # Passes 1..5: WindowServer PID changes every pass (4 exits, past the log cap of 3).
            # Passes 6..7: WindowServer PID stays stable -> settles on pass 7.
            ps_script = '''
count_file="$STUB_ROOT/ps_count"
n=$(cat "$count_file" 2>/dev/null || echo 0)
n=$((n + 1))
echo "$n" > "$count_file"
ws_pid=$((200 + n))
if [ "$n" -ge 5 ]; then ws_pid=205; fi
cat <<EOF
  $ws_pid /System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer
  194 /System/Library/CoreServices/loginwindow.app/Contents/MacOS/loginwindow
  491 /System/Library/CoreServices/Dock.app/Contents/MacOS/Dock
  500 /System/Library/CoreServices/Finder.app/Contents/MacOS/Finder
  499 /System/Library/CoreServices/SystemUIServer.app/Contents/MacOS/SystemUIServer
EOF
'''
            rc, err, out = run_reporter(root, ps_script, max_passes=10)
            self.assertEqual(rc, 0, err)
            self.assertIn('PIANO-STATE settled', out)
            # Only the first 3 WindowServer exits invoke log show.
            self.assertEqual(out.count('PIANO-WS-EXIT'), 3)
            # Passes: 1 (healthy=1), 2..5 (exits, healthy=0), 6 (healthy=1), 7 (healthy=2 -> settle).
            self.assertEqual(len(re.findall(r'^PIANO-STATE uptime_s=', out, re.M)), 7)

    def test_windowserver_continuous_exit_loop_never_settles(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            ps_script = '''
count_file="$STUB_ROOT/ps_count"
n=$(cat "$count_file" 2>/dev/null || echo 0)
n=$((n + 1))
echo "$n" > "$count_file"
ws_pid=$((200 + n))
cat <<EOF
  $ws_pid /System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer
  194 /System/Library/CoreServices/loginwindow.app/Contents/MacOS/loginwindow
  491 /System/Library/CoreServices/Dock.app/Contents/MacOS/Dock
  500 /System/Library/CoreServices/Finder.app/Contents/MacOS/Finder
  499 /System/Library/CoreServices/SystemUIServer.app/Contents/MacOS/SystemUIServer
EOF
'''
            rc, err, out = run_reporter(root, ps_script, max_passes=7)
            self.assertEqual(rc, 75, err)
            self.assertNotIn('PIANO-STATE settled', out)
            self.assertEqual(out.count('PIANO-WS-EXIT'), 3)

    def test_in_progress_report_blocks_premature_settle_and_removed_file_clears(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            pending = root / 'lib-diag/MidWrite.ips'
            retired = root / 'lib-diag/Retired/MidWrite.ips'
            partial = json.dumps({'app_name': 'MidWrite', 'bug_type': '309'}) + '\n{"procName":'
            full = make_crash_ips('MidWrite')
            # Pass 1: healthy=1. Pass 2: partial file appears (must NOT settle on pass 2!).
            # Pass 3: OSAnalytics moves completed file to Retired/ -> parsed on pass 3, stale
            # incomplete entry cleared, then passes 4 and 5 settle cleanly.
            ps_script = f'''
count_file="$STUB_ROOT/ps_count"
n=$(cat "$count_file" 2>/dev/null || echo 0)
n=$((n + 1))
echo "$n" > "$count_file"
if [ "$n" -eq 2 ]; then
    printf '%s' '{partial}' > "{pending}"
elif [ "$n" -eq 3 ]; then
    rm -f "{pending}"
    mkdir -p "{retired.parent}"
    cat <<'CRASH' > "{retired}"
{full}CRASH
fi
{HEALTHY_PS}
'''
            rc, err, out = run_reporter(root, ps_script, max_passes=8)
            self.assertEqual(rc, 0, err)
            self.assertIn('PIANO-CRASH process=MidWrite', out)
            self.assertIn('PIANO-STATE settled', out)
            self.assertEqual(len(re.findall(r'^PIANO-STATE uptime_s=', out, re.M)), 5)

    def test_single_object_json_crash_at_login_window(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            single_obj = {
                'procName': 'LegacyApp',
                'faultingThread': 0,
                'exception': {'type': 'EXC_CRASH', 'signal': 'SIGABRT', 'codes': '0'},
                'termination': {'namespace': 'SIGNAL', 'code': 6, 'indicator': 'Abort'},
                'threads': [{'triggered': True, 'frames': [{'imageIndex': 0, 'imageOffset': 8, 'symbol': 'abort', 'symbolLocation': 0}]}],
                'usedImages': [{'name': 'LegacyApp'}],
            }
            write_with_mtime(
                root / 'lib-diag/LegacyApp.ips',
                json.dumps(single_obj, indent=2) + '\n',
                BOOT_TIME + 5,
            )
            rc, err, out = run_reporter(
                root, HEALTHY_PS.replace('/Finder', '/Missing'), max_passes=4,
            )
            self.assertEqual(rc, 75, err)
            self.assertIn('PIANO-CRASH process=LegacyApp', out)
            self.assertNotIn('PIANO-STATE settled', out)
            self.assertEqual(len(re.findall(r'^PIANO-STATE uptime_s=', out, re.M)), 4)

    def test_backward_clock_step_refreshes_boottime(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            stepped_crash = root / 'lib-diag/AfterNtpStep.ips'
            body = make_crash_ips('AfterNtpStep')
            stepped_bt = BOOT_TIME - 60
            # Pass 2 simulates NTP stepping the clock back 60 s (XNU shifts kern.boottime
            # identically) and a crash occurring immediately afterwards.
            ps_script = f'''
count_file="$STUB_ROOT/ps_count"
n=$(cat "$count_file" 2>/dev/null || echo 0)
n=$((n + 1))
echo "$n" > "$count_file"
if [ "$n" -eq 2 ]; then
    echo {stepped_bt} > "$STUB_ROOT/boot_time"
    cat <<'CRASH' > "{stepped_crash}"
{body}CRASH
    "{sys.executable}" -c 'import os; os.utime("{stepped_crash}", ({stepped_bt + 5}, {stepped_bt + 5}))' || exit 1
fi
{HEALTHY_PS}
'''
            rc, err, out = run_reporter(root, ps_script, max_passes=6)
            self.assertEqual(rc, 0, err)
            self.assertEqual(out.count('PIANO-STATE uptime_s='), 4)
            self.assertEqual(out.count('PIANO-CRASH process=AfterNtpStep'), 1)
            self.assertIn('PIANO-STATE settled', out)

    def test_first_boot_time_unavailable_cannot_consume_a_retired_crash(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            write_with_mtime(root / 'db/Retired/Finder.ips', make_crash_ips('Finder', signal='OLD'), BOOT_TIME - 1)
            write_with_mtime(root / 'db/Finder.ips', make_crash_ips('Finder', signal='NEW'), BOOT_TIME)
            # The first sample has no usable boot boundary.
            ps = f'''
if [ -e "$STUB_ROOT/attempted" ]; then
    echo {BOOT_TIME} > "$STUB_ROOT/boot_time"
else
    touch "$STUB_ROOT/attempted"
fi
''' + HEALTHY_PS
            rc, err, out = run_reporter(root, ps, boot_time='unavailable')
            self.assertEqual(rc, 0, err)
            self.assertNotIn('signal=OLD', out)
            self.assertEqual(out.count('signal=NEW'), 1)
            self.assertEqual(out.count('PIANO-STATE uptime_s='), 4)
            self.assertTrue(out.endswith('PIANO-STATE settled\n'))

    def test_reserve_space_for_late_windowserver_report(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            # Fill the normal 6144 - 1792 byte allowance on the first pass.
            for i in range(40):
                name = f'Worker{i}'
                write_with_mtime(root / f'db/{name}.ips', make_crash_ips(name), BOOT_TIME + i)
            late = root / 'db/WindowServer-2.ips'
            ps = f'''
if [ -e "$STUB_ROOT/second" ]; then
    cat <<'CRASH' > "{late}"
{make_crash_ips('WindowServer')}CRASH
elif [ -e "$STUB_ROOT/attempted" ]; then
    touch "$STUB_ROOT/second"
else
    touch "$STUB_ROOT/attempted"
fi
{HEALTHY_PS}
'''
            rc, err, out = run_reporter(root, ps, max_passes=7)
            self.assertEqual(rc, 0, err)
            self.assertEqual(out.count('PIANO-CRASH process=WindowServer'), 1)
            self.assertIn('00 WindowServer+0x10 main+4', out)
            crash = ''.join(line for line in out.splitlines(True) if line.startswith(('PIANO-CRASH', '  ')))
            self.assertLessEqual(len(crash), 6144)
            # Pass 2 is unrelated. A deferred file is parsed once before the reserve is
            # released and once after. No worker is emitted twice or read on every poll.
            before, after = out.split('PIANO-CRASH process=WindowServer')
            workers = re.findall(r'PIANO-CRASH process=(Worker\d+)', after)
            self.assertTrue(workers)
            opens = [Path(path).stem for path in (root / 'opens').read_text().splitlines()]
            for name in workers:
                self.assertNotIn(f'PIANO-CRASH process={name} ', before)
                self.assertEqual(workers.count(name), 1)
                self.assertEqual(opens.count(name), 2)
            self.assertEqual(out.count('PIANO-STATE uptime_s='), 6)
            self.assertTrue(out.endswith('PIANO-STATE settled\n'))

    def test_orderly_shutdown_is_not_a_crash_or_a_guard_vote(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            halt = ('last=final-PEHaltRestart resetter=PE-off watchdog=off '
                    'trail=reboot>final-PEHaltRestart first-cause=none')
            (root / 'halt').write_text(halt + '\n')
            (root / 'tail').write_text('normal shutdown\nPIANO-CRASH process=stale\n')
            rc, err, out = run_reporter(root, HEALTHY_PS)
            self.assertEqual(rc, 0, err)
            self.assertEqual(out.count('PIANO-RESET ' + halt), 1)
            self.assertNotIn('PIANO-CRASH', out)
            self.assertNotIn('PIANO-PANIC', out)
            self.assertIn('PIANO-GUARD armed; holders guard', out)
            self.assertEqual(out.count('PIANO-STATE uptime_s='), 2)
            self.assertTrue(out.endswith('PIANO-STATE settled\n'))
            queries = (root / 'queries').read_text().splitlines()
            for key in ('piano_last_halt', 'piano_last_console_tail', 'piano_boot_guard'):
                self.assertEqual(queries.count('-n machdep.' + key), 1)
            self.assertFalse(any('=' in line for line in queries))

    def test_previous_panic_and_current_crash_are_separate(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / 'halt').write_text('last=panic resetter=panic-PE-reset watchdog=guard trail=panic first-cause=panic\n')
            (root / 'tail').write_text('== PANIC of the previous boot, 532 ms after its start ==\n'
                                       'panic(cpu 2 caller 0x1234): synthetic failure <- 0a000300\n'
                                       '== the console before the panic (124 of 124 copies, intact) ==\n'
                                       'PIANO-CRASH process=stale\n')
            write_with_mtime(root / 'db/Finder.ips', make_crash_ips('Finder'), BOOT_TIME)
            rc, err, out = run_reporter(root, HEALTHY_PS)
            self.assertEqual(rc, 0, err)
            self.assertIn('first-cause=panic', out)
            self.assertEqual(out.count('PIANO-PANIC == PANIC of the previous boot,'), 1)
            self.assertIn('machdep.piano_last_console_tail', out)
            self.assertNotIn('stale', out)
            self.assertEqual(out.count('PIANO-CRASH '), 1)
            self.assertIn('process=Finder', out)
            self.assertTrue(out.endswith('PIANO-STATE settled\n'))

    def test_older_panic_does_not_replace_latest_reset(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / 'halt').write_text('last=reboot resetter=PE-reset watchdog=off trail=reboot first-cause=guard-no-exec\n')
            (root / 'tail').write_text('== PANIC of an OLDER boot (a kernel that does not read this record ran after it), 4 ms after its start ==\n')
            rc, err, out = run_reporter(root, HEALTHY_PS)
            self.assertEqual(rc, 0, err)
            self.assertIn('PIANO-RESET last=reboot resetter=PE-reset', out)
            self.assertIn('first-cause=guard-no-exec', out)
            self.assertIn('PIANO-PANIC == PANIC of an OLDER boot', out)
            self.assertNotIn('previous boot', out)
            self.assertNotIn('PIANO-CRASH', out)
            self.assertEqual(out.count('PIANO-STATE uptime_s='), 2)

    def test_missing_reset_evidence_does_not_invent_a_cause(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            rc, err, out = run_reporter(root, HEALTHY_PS)
            self.assertEqual(rc, 0, err)
            self.assertEqual(out.count('PIANO-RESET unavailable'), 1)
            self.assertNotIn('PIANO-PANIC', out)
            self.assertTrue(out.endswith('PIANO-STATE settled\n'))

    def test_out_of_order_reports_across_roots(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            write_with_mtime(root / 'lib-diag/A.ips', make_crash_ips('Worker', signal='LATER'), BOOT_TIME + 30)
            write_with_mtime(root / 'mobile-crash/Z.IPS', make_crash_ips('Worker', signal='FIRST'), BOOT_TIME)
            write_with_mtime(root / 'db/B.ips', make_crash_ips('Other'), BOOT_TIME + 10)
            write_with_mtime(root / 'db/WindowServer_1.ips', make_crash_ips('WindowServer'), BOOT_TIME + 40)
            write_with_mtime(root / 'lib-diag/metric.ips', json.dumps(
                {'procName': 'Metric', 'threads': [], 'bug_type': '298'}), BOOT_TIME)
            write_with_mtime(root / 'db/invalid.ips', json.dumps(
                {'procName': 'Bad', 'threads': [], 'exception': 'malformed'}), BOOT_TIME)
            (root / 'db/link.ips').symlink_to(root / 'lib-diag/A.ips')
            rc, err, out = run_reporter(root, HEALTHY_PS)
            self.assertEqual(rc, 0, err)
            self.assertEqual(re.findall(r'^PIANO-CRASH process=(\w+)', out, re.M), ['WindowServer', 'Worker', 'Other'])
            self.assertIn('signal=FIRST', out)
            self.assertNotIn('LATER', out)
            self.assertIn('00 Worker+0x10 main+4', out)
            self.assertEqual(len((root / 'opens').read_text().splitlines()), 6)
            self.assertEqual(out.count('PIANO-STATE uptime_s='), 3)
            self.assertTrue(out.endswith('PIANO-STATE settled\n'))

    def test_no_quiet_credit_for_failed_process_sample(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            ps = HEALTHY_PS + '''
if [ ! -e "$STUB_ROOT/sampled" ]; then
    touch "$STUB_ROOT/sampled"
    exit 1
fi
'''
            rc, err, out = run_reporter(root, ps)
            self.assertEqual(rc, 0, err)
            self.assertEqual(out.count('PIANO-STATE uptime_s='), 3)
            self.assertTrue(out.endswith('PIANO-STATE settled\n'))


if __name__ == '__main__':
    unittest.main()
