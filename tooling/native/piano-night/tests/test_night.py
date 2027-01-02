#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""piano-night.sh against stand-ins of pmset, ioreg, sysctl and date: a made-up night, the lines of the logs as macOS and the kernel
write them. python3 tooling/native/piano-night/tests/test_night.py"""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / 'piano-night.sh'
STUBS = {
    'id': 'echo "${FAKE_UID:-0}"',
    'date': 'cat "$T/$PHASE/date"',
    'ioreg': 'cat "$T/$PHASE/ioreg"',
    'sysctl': 'cat "$T/$PHASE/$2" 2> /dev/null',
    'pmset': 'case "$*" in "-g log") cat "$T/pmset-log" ;; "-g custom") cat "$T/custom" ;; "-g assertions") cat "$T/assertions" ;; *) echo "$*" >> "$T/writes" ;; esac',
}
IOREG = '''+-o AppleSmartBattery  <class AppleSmartBattery, id 0x1, registered, matched, active, busy 0 (0 ms), retain 8>
    {
      "CurrentCapacity" = %d
      "AppleRawCurrentCapacity" = %d
      "AppleRawMaxCapacity" = 8800
      "ExternalConnected" = %s
    }
'''
SLEEP = ('on; state 3, poll 100 ms, wake mask 0x17, max 0 s; suspends %d (aborted %d), last 590010 ms by power-key, total %d ms; '
         'wakes: power-key %d lid 0 usb 0 volume-down 0 timer 0 irq 0 keyboard 0 cancelled 0 rtc %d bluetooth 0; driver cancels on '
         '(0 cancelled, 1 refused); rpmh aosd 0 entries 0.000 s, cxsd %d entries %.3f s, ddr  %d entries %.3f s; smem apss 1/2.0s\n')
USING = '           \t'
PMSET = '''2026-12-30 22:00:00 +0800 Sleep               \tEntering Sleep state due to 'Software Sleep pid=1':TCPKeepAlive=active Using Batt (Charge:99%) 900 secs
2026-12-30 23:00:20 +0800 Sleep               \tEntering Sleep state due to 'Software Sleep pid=555':TCPKeepAlive=active Using Batt (Charge:81%) 7200 secs
2026-12-30 23:00:21 +0800 Wake Requests       \t[*process=mDNSResponder request=Maintenance deltaSecs=7198 wakeAt=2026-12-31 01:00:20 info="upkeep wake"] [process=powerd request=CSPNEvaluation deltaSecs=7253 wakeAt=2026-12-31 01:01:14]
2026-12-31 01:00:20 +0800 DarkWake            \tDarkWake from Invalid [CDN] : due to rtc/Maintenance Using Batt (Charge:80%) 11 secs
2026-12-31 01:00:21 +0800 Assertions          \tPID 238(mDNSResponder) Released MaintenanceWake "mDNSResponder:maintenance" 00:00:01  id:0x0xd00008326 [System: PrevIdle]
2026-12-31 01:00:31 +0800 Sleep               \tEntering Sleep state due to 'Maintenance Sleep':TCPKeepAlive=active Using Batt (Charge:80%) 21589 secs
2026-12-31 01:00:32 +0800 Wake Requests       \t[*process=mDNSResponder request=Maintenance deltaSecs=7198 wakeAt=2026-12-31 03:00:31 info="upkeep wake"]
2026-12-31 07:00:20 +0800 Wake                \tWake from Invalid [CDNVA] : due to piano.power-key/UserActivity Assertion Using Batt (Charge:78%)
2026-12-31 07:00:25 +0800 Assertions          \tPID 700(Chat Program) Released PreventUserIdleSystemSleep "a call" 08:10:05  id:0x0x100008300 [System: PrevIdle]
2026-12-31 09:00:00 +0800 DarkWake            \tDarkWake from Invalid [CDN] : due to rtc/Later Using Batt (Charge:70%) 11 secs
'''.replace('\n', USING + '\n')
SLEEPD_BEFORE = '12-30 21:00:00 piano-sleepd: stays awake: Old Program (9) before the night\n'
SLEEPD = '''12-30 22:50:00 piano-sleepd: armed: NativeGopDisplay off (grace 15s)
12-30 22:50:15 piano-sleepd: stays awake: Chat Program (700) a call
12-30 23:00:19 piano-sleepd: has had its ten minutes: Chat Program (700) a call
12-30 23:00:19 piano-sleepd: sleep: entering IOPMSleepSystem
12-31 07:00:21 piano-sleepd: awake again
12-31 07:00:22 piano-sleepd: disarmed: display is on
'''


class Night(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.t = Path(tmp.name)
        (self.t / 'bin').mkdir()
        for name, body in STUBS.items():
            (self.t / 'bin' / name).write_text('#!/bin/bash\n' + body + '\n')
            (self.t / 'bin' / name).chmod(0o755)
        (self.t / 'pmset-log').write_text(PMSET)
        (self.t / 'custom').write_text('Battery Power:\n displaysleep 5\n powernap             0\nAC Power:\n powernap             1\n')
        (self.t / 'assertions').write_text('   pid 700(Chat Program): [0x000000b300098590] 08:00:00 PreventUserIdleSystemSleep named: "a call"  \n'
                                           '   pid 100(WindowServer): [0x000000b300098591] 08:00:00 UserIsActive named: "x"  \n')
        self.log = self.t / 'sleepd.log'
        self.log.write_text(SLEEPD_BEFORE)
        self.phase('evening', '1798642200 2026-12-30 22:50:00', IOREG % (81, 7128, 'No'), SLEEP % (10, 1, 1000000, 3, 7, 40, 900, 40, 950))
        self.phase('morning', '1798671630 2026-12-31 07:00:30', IOREG % (78, 6900, 'No'),
                   SLEEP % (12, 1, 1000000 + 28789000, 4, 8, 90, 900 + 28501.1, 90, 950 + 28645.0))

    def phase(self, name, date, ioreg, sleep, boot='A'):
        d = self.t / name
        d.mkdir(exist_ok=True)
        for f, text in (('date', date), ('ioreg', ioreg), ('machdep.piano_sleep', sleep), ('kern.bootsessionuuid', boot + '\n')):
            (d / f).write_text(text)

    def run_(self, cmd, phase, rc=0, **env):
        r = subprocess.run(['bash', str(SCRIPT), cmd, str(self.t / 'out')], capture_output=True, text=True, timeout=30,
                           env={**os.environ, 'PATH': f'{self.t}/bin:/usr/bin:/bin', 'T': str(self.t), 'PHASE': phase,
                                'PIANO_NIGHT_SLEEPD_LOG': str(self.log), **env})
        self.assertEqual(r.returncode, rc, r.stdout + r.stderr)
        return r.stdout + r.stderr

    def night(self):
        evening = self.run_('start', 'evening')
        with self.log.open('a') as f:
            f.write(SLEEPD)
        return evening, self.run_('read', 'morning')

    def test_a_night(self):
        evening, text = self.night()
        self.assertIn('81 %, 7128 mAh, Power Nap on battery: 0', evening)
        self.assertIn('pid 700(Chat Program): 08:00:00 PreventUserIdleSystemSleep named: "a call"', evening)
        self.assertNotIn('UserIsActive', evening)
        for line in (
                'from 2026-12-30 22:50:00 to 2026-12-31 07:00:30: 8.18 h',
                'battery: 81 % -> 78 %, 7128 -> 6900 mAh: 228 mAh (+-4) = 0.32 % an hour, 28 mA on average',
                'asleep: 97.8 % of the time (8.00 h) in 2 sleeps, 0 given up',
                'low power while asleep: CX off 99.0 %, memory in self-refresh 99.5 %',
                'woken by (kernel): power-key 1 rtc 1',
                'Power Nap on battery: off',
                'wakes (macOS): 2, awake for 11 s before the last one',
                '    1 x DarkWake rtc/Maintenance                         11 s',
                '  next wake asked for by mDNSResponder Maintenance: 2 times',
                '  01:00:20  DarkWake rtc/Maintenance                                 11 s   80 %',
                '  07:00:20  Wake     piano.power-key/UserActivity Assertion         to now   78 %',
                '   29405 s  Chat Program PreventUserIdleSystemSleep',
                '     604 s  Chat Program a call',
                '  ten minutes used up by Chat Program a call'):
            self.assertIn(line + '\n', text)
        self.assertNotIn('!!', text)
        self.assertNotIn('rtc/Later', text)         # after the reading
        self.assertNotIn('Old Program', text)       # before it
        self.assertFalse((self.t / 'writes').exists(), 'it changes no setting')
        again = self.run_('report', 'morning', FAKE_UID='501')
        self.assertEqual(again + f'kept in {self.t}/out\n', text)

    def test_nothing_is_left_running(self):
        before = subprocess.run(['pgrep', '-f', str(self.t)], capture_output=True, text=True).stdout
        self.run_('start', 'evening')
        self.assertEqual(subprocess.run(['pgrep', '-f', str(self.t)], capture_output=True, text=True).stdout, before)

    def test_a_restart(self):
        self.phase('morning', '1798671630 2026-12-31 07:00:30', IOREG % (60, 5300, 'No'), SLEEP % (1, 0, 3600000, 1, 0, 9, 3564.0, 9, 3564.0), 'B')
        text = self.night()[1]
        self.assertIn('!! the tablet was restarted in between', text)
        self.assertIn('asleep: 12.2 % of the time (1.00 h) in 1 sleeps, 0 given up\n', text)
        self.assertIn('woken by (kernel): power-key 1\n', text)

    def test_a_charger(self):
        self.phase('evening', '1798642200 2026-12-30 22:50:00', IOREG % (81, 7128, 'Yes'), SLEEP % (10, 1, 1000000, 3, 7, 40, 900, 40, 950))
        (self.t / 'pmset-log').write_text(PMSET.replace('Using Batt (Charge:80%) 11', 'Using AC (Charge:80%) 11'))
        evening, text = self.night()
        self.assertIn('!! a charger is in', evening)
        self.assertIn('!! a charger was in at the start or the end', text)
        self.assertIn('!! macOS saw a charger in between', text)

    def test_the_log_began_anew(self):
        self.log.write_text(SLEEPD_BEFORE * 100)
        self.run_('start', 'evening')
        self.log.write_text(SLEEPD)
        self.assertIn('604 s  Chat Program', self.run_('read', 'morning'))

    def test_a_program_that_still_holds(self):
        self.run_('start', 'evening')
        with self.log.open('a') as f:
            f.write(SLEEPD.splitlines()[1] + '\n')
        self.assertIn('  to now   Chat Program a call\n', self.run_('read', 'morning'))

    def test_refusals(self):
        self.assertIn('with sudo', self.run_('start', 'evening', 1, FAKE_UID='501'))
        self.assertIn('no start', self.run_('read', 'morning', 1))
        self.phase('evening', '1 x y', '', '')
        self.assertIn('no battery reading', self.run_('start', 'evening', 1))


if __name__ == '__main__':
    unittest.main()
