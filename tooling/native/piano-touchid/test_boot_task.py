#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Host tests of piano-touchid.sh, of its unit and task, with stand-ins for launchctl, ioreg, logger, the service and piano-esp-fat in a
temporary directory. The rule they hold: whatever is missing or fails, exactly one service answers com.apple.biometrickitd in the end, and
it is Apple's. Nothing of this computer's launchd is asked, and the real service is not run."""
import hashlib
import os
from pathlib import Path
import plistlib
import re
import subprocess
import tempfile
import tomllib
import unittest

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]
SCRIPT = HERE / 'piano-touchid.sh'
APPLE, OURS = 'com.apple.biometrickitd', 'com.unixnu.piano-touchid'
NAMES = ('gfpia.elf', 'piano-goodix-cap-s.bin', 'piano-goodix-dubai-u4.bin')
# One file per loaded job in $STATE/jobs. FAIL_<verb>_<job with _> makes that call fail without a change; SLOW keeps a job for one print.
LAUNCHCTL = r'''#!/bin/sh
echo "$*" >> "$STATE/calls"
last=$2; [ "$1" != bootstrap ] || last=$(basename "$3" .plist)
job=${last#system/}
eval "fail=\${FAIL_$1_$(echo "$job" | tr .- __):-}"
[ -z "$fail" ] || exit 5
case $1 in
  print) [ ! -e "$STATE/leaving/$job" ] || { rm "$STATE/leaving/$job" "$STATE/jobs/$job"; exit 0; }
         [ -e "$STATE/jobs/$job" ] ;;
  bootout) [ -e "$STATE/jobs/$job" ] || exit 3
           if [ -n "${SLOW:-}" ]; then : > "$STATE/leaving/$job"; exit 36; fi; rm "$STATE/jobs/$job" ;;
  bootstrap) [ "$2" = system ] && [ -f "$3" ] || exit 2
             [ -z "$(ls "$STATE/jobs")" ] || { echo "two services" >> "$STATE/wrong"; exit 5; }
             : > "$STATE/jobs/$job" ;;
  kickstart) [ -e "$STATE/jobs/$job" ] && : > "$STATE/started" ;;
  *) exit 64 ;;
esac
'''
IOREG = r'''#!/bin/sh
case "$*" in
  "-rd1 -c PianoFingerprint") [ -z "${DRIVER:-}" ] || printf '+-o PianoFingerprint  <class PianoFingerprint>\n  {\n    "memory-held" = No\n    "IOClass" = "PianoFingerprint"\n    "sensor-powered" = Yes\n    "rpmb-reads" = 3\n  }\n' ;;
  "-r -c IOMedia -d 1 -w0 -l") printf '+-o userdata@20  <class IOMedia>\n  "BSD Name" = "disk0s20"\n+-o ESP@1  <class IOMedia>\n'
                               printf '  "Content" = "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"\n  "BSD Name" = "disk0s1"\n' ;;
  *) exit 1 ;;
esac
'''
FAT = r'''#!/bin/sh
echo "fat $*" >> "$STATE/calls"
[ "$1" = get ] && [ "$2" = /dev/rdisk0s1 ] && cp "$STATE/esp/$3" "$4"
'''
DAEMON = '#!/bin/sh\necho "daemon $*" >> "$STATE/calls"\n[ "$*" = --check ] && [ -z "${CHECK_FAILS:-}" ] && [ -f "$FIRMWARE/gfpia.elf" ]\n'


class BootTask(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix='test-touchid-')
        self.addCleanup(temporary.cleanup)
        self.top = Path(temporary.name)
        self.root, self.state = self.top / 'root', self.top / 'state'
        self.firmware = self.root / 'Library/Application Support/PianoFingerprint/firmware'
        self.enrolled = self.root / 'private/var/db/piano-goodix/enrolled'
        for directory in (self.state / 'jobs', self.state / 'leaving', self.state / 'esp', self.enrolled.parent, self.top / 'bin'):
            directory.mkdir(parents=True)
        self.write(self.root / f'System/Library/LaunchDaemons/{APPLE}.plist', '')
        self.write(self.root / f'usr/local/share/piano-touchid/{OURS}.plist', '')
        self.program(self.root / 'usr/local/libexec/piano-biometrickitd', DAEMON)
        self.program(self.root / 'usr/local/libexec/piano-update/piano-esp-fat', FAT)
        self.program(self.top / 'bin/launchctl', LAUNCHCTL)
        self.program(self.top / 'bin/ioreg', IOREG)
        self.program(self.top / 'bin/logger', '#!/bin/sh\n')
        self.program(self.top / 'bin/sync', '#!/bin/sh\n')
        (self.state / 'jobs' / APPLE).touch()

    @staticmethod
    def write(path, text):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)

    def program(self, path, text):
        self.write(path, text)
        path.chmod(0o755)

    def esp(self, mark='1', **broken):
        folder = self.state / 'esp/EFI/UniXNU/firmware/PianoFingerprint'
        folder.mkdir(parents=True, exist_ok=True)
        sums = ''
        for name in NAMES:
            data = f'{name} {mark}'.encode()
            sums += f'{hashlib.sha256(data).hexdigest()}  {name}\n'
            (folder / name).write_bytes(broken.get(name.split('.')[0].replace('-', '_'), data))
        (folder / 'SHA256SUMS').write_text(sums)
        return folder

    def run_script(self, verb='boot', driver='1', **extra):
        (self.state / 'calls').write_text('')
        ran = subprocess.run(['/bin/sh', str(SCRIPT), verb], capture_output=True, text=True, timeout=60, env={
            'PATH': f'{self.top / "bin"}:/usr/bin:/bin', 'STATE': str(self.state), 'PIANO_TOUCHID_ROOT': str(self.root),
            'FIRMWARE': str(self.firmware), 'DRIVER': driver, **extra})
        self.assertFalse((self.state / 'wrong').exists(), ran.stdout)
        self.calls = (self.state / 'calls').read_text()
        return ran.returncode, ran.stdout

    def jobs(self):
        return sorted(path.name for path in (self.state / 'jobs').iterdir())

    def changes(self):
        return [line for line in self.calls.splitlines() if line.split()[0] in ('bootout', 'bootstrap', 'kickstart')]

    def test_our_service_takes_the_place(self):
        self.esp()
        code, out = self.run_script()
        self.assertEqual((code, self.jobs()), (0, [OURS]), out)
        self.assertEqual(sorted(p.name for p in self.firmware.iterdir()), sorted((*NAMES, 'SHA256SUMS')))
        self.assertFalse((self.state / 'started').exists(), 'no finger is enrolled: no process')
        self.enrolled.touch()
        self.assertEqual(self.run_script()[0], 0)
        self.assertTrue((self.state / 'started').exists())
        self.assertEqual(self.changes(), [f'kickstart system/{OURS}'])
        self.assertNotIn('gfpia', self.calls)   # the files are here: not read again

    def test_launchd_takes_its_time(self):
        self.esp()
        self.assertEqual((self.run_script(SLOW='1')[0], self.jobs()), (0, [OURS]))

    def test_nothing_is_touched_without_driver_files_or_known_macos(self):
        self.assertEqual(self.run_script()[0], 0)   # no files on the ESP or here
        self.assertEqual((self.jobs(), self.changes()), ([APPLE], []))
        self.esp()
        for extra in (dict(driver=''), dict(CHECK_FAILS='1')):
            self.assertEqual(self.run_script(**extra)[0], 0)
            self.assertEqual((self.jobs(), self.changes()), ([APPLE], []), extra)

    def test_apples_service_is_back_after_any_failure(self):
        self.esp()
        self.enrolled.touch()
        ours = OURS.replace('.', '_').replace('-', '_')
        for name in (f'FAIL_bootstrap_{ours}', f'FAIL_kickstart_{ours}'):
            self.assertEqual(self.run_script(**{name: '1'})[0], 0, name)   # else PianoHelper tries again and again
            self.assertEqual(self.jobs(), [APPLE], name)
        self.assertEqual(self.run_script(FAIL_bootout_com_apple_biometrickitd='1')[0], 0)
        self.assertEqual(self.jobs(), [APPLE])

    def test_damaged_or_incomplete_files_are_not_taken(self):
        folder = self.esp(gfpia=b'other')
        self.run_script()
        self.assertEqual((self.jobs(), self.firmware.exists()), ([APPLE], False))
        self.esp()
        (folder / NAMES[2]).unlink()
        self.run_script()
        self.assertEqual((self.jobs(), self.firmware.exists()), ([APPLE], False))
        self.esp()
        sums = folder / 'SHA256SUMS'
        sums.write_text(''.join(sums.read_text().splitlines(True)[1:]))   # a file the list does not name
        self.run_script()
        self.assertEqual((self.jobs(), self.firmware.exists()), ([APPLE], False))
        self.esp()
        self.run_script()
        self.esp('2', gfpia=b'damaged')   # newer ones that are damaged: those here stay
        self.run_script()
        self.assertEqual((self.firmware / NAMES[0]).read_bytes(), b'gfpia.elf 1')
        self.esp('2')
        self.run_script()
        self.assertEqual((self.firmware / NAMES[0]).read_bytes(), b'gfpia.elf 2')
        self.assertFalse(self.firmware.with_name('firmware.new').exists())

    def test_the_switch(self):
        self.esp()
        self.run_script()
        self.assertEqual((self.run_script('off')[0], self.jobs()), (0, [APPLE]))
        self.assertEqual((self.run_script()[0], self.jobs(), self.changes()), (0, [APPLE], []))
        self.assertEqual((self.run_script('on')[0], self.jobs()), (0, [OURS]))
        self.assertEqual((self.run_script('back')[0], self.jobs()), (0, [APPLE]))
        self.assertEqual(self.run_script('back')[0], 0)
        self.assertEqual((self.jobs(), self.changes()), ([APPLE], []))
        self.assertEqual(self.run_script('else')[0], 64)

    def test_the_state_for_a_problem_report(self):
        def state(**extra):
            jobs = self.jobs()
            code, out = self.run_script('state', **extra)
            self.assertEqual((code, self.jobs(), self.changes()), (0, jobs, []), out)
            self.assertNotIn('fat ', self.calls)
            self.assertNotIn('daemon', self.calls)   # root's driver would refuse it
            return out.strip()
        self.assertEqual(state(driver=''), 'switched_off=0 driver=0 files=none service=apple')
        self.esp()
        self.run_script()
        properties = ' memory-held=No sensor-powered=Yes rpmb-reads=3'
        self.assertEqual(state(), 'switched_off=0 driver=1 files=ok service=ours' + properties)
        (self.firmware / NAMES[1]).write_bytes(b'damaged')
        self.run_script('off')
        self.assertEqual(state(), 'switched_off=1 driver=1 files=damaged service=apple' + properties)
        (self.state / 'jobs' / APPLE).unlink()
        self.assertIn(' service=none ', state())

    def test_unit_task_and_job(self):
        unit, = [u for u in tomllib.loads((REPO / 'configs/userland.toml').read_text())['unit'] if u['name'] == 'piano-touchid']
        places = {f['dest']: f.get('source') or f['output'] for f in unit['file']}
        self.assertEqual(sorted(places), ['/usr/local/libexec/piano-biometrickitd', '/usr/local/libexec/piano-touchid',
                                          f'/usr/local/share/piano-touchid/{OURS}.plist'])
        job = plistlib.loads((HERE / f'{OURS}.plist').read_bytes())
        self.assertEqual((job['Label'], job['ProgramArguments'], job['MachServices']),
                         (OURS, ['/usr/local/libexec/piano-biometrickitd'], {APPLE: True}))
        for key in ('RunAtLoad', 'KeepAlive', 'StandardOutPath', 'StandardErrorPath'):
            self.assertNotIn(key, job)   # runs when it is asked, and writes no file
        self.assertTrue(job['AbandonProcessGroup'])   # the service may hand back while launchd ends it
        row = re.search(r'\.label = "com\.unixnu\.piano-touchid-boot",(.*?) \},\n', (REPO / 'tooling/userland/startup-jobs/tasks.h').read_text(), re.S)
        self.assertIn('{"/usr/local/libexec/piano-touchid", "boot", NULL}', row[1])
        self.assertIn('AT_LOAD | ONLY_ONCE', row[1])


if __name__ == '__main__':
    unittest.main()
