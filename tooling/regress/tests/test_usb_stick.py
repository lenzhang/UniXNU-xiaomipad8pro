#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2027 Leo Zhang.
"""usb-stick.sh on a made-up registry: a stick that works, the port of v1.3.7 that stays empty, and a failure at each later step (W-585)."""
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parent.parent / 'usb-stick.sh'
STEPS = ('5 V', 'host mode', 'device', 'disk', 'volume', 'write and read')
EMPTY = 'empty; pins: USB; controller: device'
STICK = 'UFP (USB), we source, USB default; pins: USB, normal; controller: {}'
# ioreg as the script asks it. The stick is put in at the third look; VBUS is in a new report at every look.
IOREG = r'''#!/bin/bash
count=$(cat "$FAKE/count" 2>/dev/null || echo 0)
case "$*" in
  *PianoUsbHost*)
    echo $((count + 1)) > "$FAKE/count"
    if [ "$count" -ge 2 ]; then port=$FAKE_PORT; else port=$FAKE_EMPTY; fi
    printf '    "piano-usbhost-port" = "%s"\n    "piano-usbhost-last-loan" = "none"\n' "$port" ;;
  *PianoPower*)
    if [ "$count" -ge 3 ]; then mv=$FAKE_MV; else mv=1900; fi
    printf '    "PianoCharge" = {"ContractSeq"=7,"Seq"=%s,"InputValid"=3,"VBUS"=%s,"IBUS"=0}\n' "$count" "$mv" ;;
  *IOUSBHostDevice*)
    [ "$count" -ge 4 ] || exit 0
    [ -z "$FAKE_DEVICE" ] || printf '+-o %s@00100000  <class IOUSBHostDevice, id 0x1, registered>\n' "$FAKE_DEVICE"
    [ -z "$FAKE_DISK" ] || printf '  |   "BSD Name" = "disk4"\n  |     "BSD Name" = "disk4s1"\n' ;;
esac
'''
MOUNT = r'''#!/bin/bash
echo '/dev/disk3s1 on / (apfs, local)'
echo "/dev/disk9s1 on $FAKE_OTHER (apfs, local)"
[ -z "$FAKE_MOUNTED" ] || echo "/dev/disk4s1 on $FAKE_STICK_PATH ($FAKE_MOUNTED)"
'''


class StickRow(unittest.TestCase):
    def run_row(self, port=STICK.format('USB 3 host'), mv=5080, device='Flash Disk', disk='1', mounted='exfat, local', seconds=9):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp).resolve()
            fake, stick, other = root / 'bin', root / 'MY STICK', root / 'another disk'
            for folder in (fake, stick, other):
                folder.mkdir()
            (stick / 'photo.jpg').write_text('theirs')
            for name, text in {'ioreg': IOREG, 'mount': MOUNT, 'log': '#!/bin/bash\n', 'sw_vers': '#!/bin/bash\necho 1\n'}.items():
                (fake / name).write_text(text)
                (fake / name).chmod(0o755)
            p = subprocess.run(['/bin/bash', SCRIPT, 'here'], capture_output=True, text=True, timeout=90, env={
                **os.environ, 'PATH': f'{fake}:{os.environ["PATH"]}', 'FAKE': str(root), 'TMPDIR': str(root), 'FAKE_EMPTY': EMPTY, 'FAKE_PORT': port,
                'FAKE_MV': str(mv), 'FAKE_DEVICE': device, 'FAKE_DISK': disk, 'FAKE_MOUNTED': mounted, 'FAKE_STICK_PATH': str(stick), 'FAKE_OTHER': str(other),
                'USB_STICK_SECONDS': str(seconds), 'USB_STICK_MB': '2'})
            left = [str(f.relative_to(root)) for top in (stick, other) for f in top.rglob('*')]
            self.assertEqual(left, ['MY STICK/photo.jpg'], 'only their own file is on the disks')
            self.assertEqual((stick / 'photo.jpg').read_text(), 'theirs')
        rows = {line[9:].split(':')[0]: line[4:8] for line in p.stdout.splitlines() if line.startswith('ROW ')}
        self.assertEqual(tuple(rows), STEPS, p.stdout + p.stderr)
        failed = [step for step in STEPS if rows[step] == 'FAIL']
        self.assertEqual(sum(' s | port ' in line for line in p.stdout.splitlines()), seconds, 'one line a second')
        self.assertEqual((p.returncode, p.stdout.splitlines()[-1]), (1, 'RESULT FAIL') if failed else (0, 'RESULT PASS'), p.stdout)
        return failed, p.stdout

    def test_rows(self):
        cases = {
            'works': ({}, []),
            'v1.3.7, the port stays empty': ({'port': EMPTY, 'mv': 1900, 'device': '', 'disk': '', 'mounted': ''}, list(STEPS)),
            'a computer, not a stick': ({'port': 'DFP (USB), we sink, PD; pins: USB; controller: device', 'device': '', 'disk': '', 'mounted': ''},
                                        list(STEPS)),
            'no 5 V': ({'mv': 1900}, ['5 V']),
            'no host mode': ({'port': STICK.format('device'), 'device': '', 'disk': '', 'mounted': ''}, list(STEPS[1:])),
            'a mouse': ({'disk': '', 'mounted': ''}, list(STEPS[3:])),
            'not mounted': ({'mounted': ''}, list(STEPS[4:])),
            'read only': ({'mounted': 'ntfs, local, read-only'}, list(STEPS[5:])),
        }
        with ThreadPoolExecutor(len(cases)) as pool:
            runs = {name: pool.submit(self.run_row, **change) for name, (change, _) in cases.items()}
        for name, (_, failed) in cases.items():
            with self.subTest(name):
                got, text = runs[name].result()
                self.assertEqual(got, failed, text)

    def test_start_on_a_tablet(self):
        """The helper gets the script itself, and the row goes on without the connection."""
        with tempfile.TemporaryDirectory() as temp:
            helper = Path(temp) / 'helper'
            helper.write_text('#!/bin/bash\necho "$2" >> "$SEEN"\ncase $2 in f=*) cat > "$SEEN.sent"; echo /private/var/tmp/usb-stick-1.log ;; esac\n')
            helper.chmod(0o755)
            seen = Path(temp) / 'seen'
            subprocess.run(['/bin/bash', SCRIPT, 'pad1'], capture_output=True, text=True, timeout=30, check=True,
                           env={**os.environ, 'PIANO_PSSH': str(helper), 'SEEN': str(seen)})
            self.assertEqual(Path(f'{seen}.sent').read_bytes(), SCRIPT.read_bytes())
            self.assertRegex(seen.read_text(), r'nohup .* here > "\$f\.log" 2>&1 < /dev/null &')


if __name__ == '__main__':
    unittest.main()
