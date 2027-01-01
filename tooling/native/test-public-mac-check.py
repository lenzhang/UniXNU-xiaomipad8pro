#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host test of piano-public-mac-check.sh: the tablet's commands are stand-ins from PATH, its files a scratch folder."""
import os
import subprocess
import tempfile
import threading
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

SCRIPT = Path(__file__).resolve().parent / 'piano-public-mac-check.sh'
MAC = 0x70010000f388828a        # a Mac's own value
INTERNAL = 0x70000000f388828e   # tablet 1 with v1.3.7
STORE = 'Users/u/Library/Application Support/com.apple.wallpaper/Store/Index.plist'
ASSETS = 'System/Library/AssetsV2/com_apple_MobileAsset_DesktopPicture'
GOOD = {
    'id': 'case "$*" in -u) echo 0 ;; *) echo 501 ;; esac',
    'csrutil': 'echo "System Integrity Protection status: enabled."',
    'sysctl': f'echo {MAC}',
    'ioreg': "echo '      \"internal-use-only-unit\" = <00000000>'",
    'stat': 'echo u',
    'pgrep': ':',
    'dscl': 'echo "NFSHomeDirectory: $ROOT/Users/u"',
    'systemextensionsctl': r"printf '*\t*\tTEAM\tcom.unixnu.PianoCamera.Extension (1.0/1)\tPianoCamera\t[activated enabled]\n'",
    # the click: the picture arrives after the settings were opened
    'launchctl': f'mkdir -p "$ROOT/{ASSETS}/new.asset/AssetData" && dd if=/dev/zero of="$ROOT/{ASSETS}/new.asset/AssetData/Big Sur.heic" bs=1024 count=1500 2>/dev/null',
    'softwareupdate': ':',
    'log': "echo 'requested server URL for asset type com.apple.MobileAsset.DesktopPicture and the url is https://mesu.apple.com/assets/macos/'\n"
           "echo 'Catalog download for: com.apple.MobileAsset.DesktopPicture got: 41 assets'",
}

START = threading.Lock()   # a process that starts while another check writes its commands holds them open: "text file busy" on Linux


def check(wait='2', files=None, **changed):
    with tempfile.TemporaryDirectory(prefix='public-mac-') as scratch:
        root, commands = Path(scratch) / 'root', Path(scratch) / 'bin'
        commands.mkdir()
        with START:
            for name, text in {**GOOD, **changed}.items():
                (commands / name).write_text(f'#!/bin/sh\n{text}\n')
                (commands / name).chmod(0o755)
        for name, size in {'Library/Desktop Pictures/Golden Gate.jpg': 1, STORE: 1, f'{ASSETS}/old.asset/AssetData/Old.heic': 1500 << 10,
                           **(files or {})}.items():
            path = root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            if size is not None:
                path.write_bytes(size if isinstance(size, bytes) else bytes(size))
        env = {'PATH': f'{commands}:/usr/bin:/bin', 'ROOT': str(root), 'PIANO_CHECK_ROOT': str(root), 'PIANO_CHECK_STEP': '1'}
        with START:
            run = subprocess.Popen(['/bin/sh', str(SCRIPT), wait], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        out, err = run.communicate(timeout=60)
        done = subprocess.CompletedProcess(run.args, run.returncode, out, err)
        rows = {line.split(':')[0].split(' ', 1)[1]: line for line in done.stdout.splitlines() if line.startswith(('PASS ', 'FAIL '))}
        return done, rows


class Rows(unittest.TestCase):
    def test_a_mac_passes(self):
        done, rows = check()
        self.assertEqual((done.returncode, done.stderr), (0, ''), done.stdout)
        self.assertEqual(set(rows), {'csrutil', 'osvariant', 'device tree', 'no /AppleInternal', 'desktop', 'default picture', 'camera',
                                     'catalog', 'wallpaper'})
        self.assertIn('new.asset/AssetData/Big Sur.heic', rows['wallpaper'])

    def test_each_fault_fails_its_row_alone(self):
        url = "echo 'the url is https://{}/x'\n" + GOOD['log']
        faults = {
            'csrutil': {'csrutil': 'echo "System Integrity Protection status: enabled (Apple Internal)."'},
            'osvariant': {'sysctl': f'echo {INTERNAL}'},
            'osvariant ': {'sysctl': 'exit 1'},
            'device tree': {'ioreg': "echo '      \"internal-use-only-unit\" = <01000000>'"},
            'no /AppleInternal': {'files': {'System/Volumes/Data/AppleInternal/x': None}},
            'desktop': {'pgrep': '[ "$2" != Dock ]'},
            'default picture': {'files': {STORE: b'file:///System/Library/Wallpapers/.default/DefaultAerial.jpg'}},
            'camera': {'systemextensionsctl': GOOD['systemextensionsctl'].replace('activated enabled', 'activated waiting for user')},
            'camera ': {'systemextensionsctl': 'echo "0 extension(s)"'},
            'catalog': {'log': url.format('basejumper.apple.com')},
            'catalog ': {'log': url.format('gdmf-staging-int.apple.com')},
            'catalog  ': {'log': url.format('assets-external.sd.apple.com')},
            'catalog   ': {'log': GOOD['log'].splitlines()[0]},                       # asked, no answer
            'wallpaper': {'launchctl': ':'},
        }
        with ThreadPoolExecutor() as pool:
            for (name, _), (done, rows) in zip(faults.items(), pool.map(lambda fault: check(**fault), faults.values())):
                with self.subTest(name):
                    self.assertEqual(done.returncode, 1, done.stdout)
                    self.assertEqual([row for row, line in rows.items() if line.startswith('FAIL')], [name.strip()], done.stdout)

    def test_a_picture_arrives_wherever_macos_puts_it(self):
        def click(case):
            folder, size = case
            return check(files={f'Users/u/{folder}/there before.mov': 1500 << 10}, launchctl=f'mkdir -p "$ROOT/Users/u/{folder}" && '
                         f'dd if=/dev/zero of="$ROOT/Users/u/{folder}/a b.mov" bs=1024 count={size} 2>/dev/null')
        cases = [(folder, size) for size in (1500, 10) for folder in (   # 10 KB is no picture
            'Library/Application Support/com.apple.wallpaper/aerials/videos',
            'Library/Containers/com.apple.NeptuneOneExtension/Data/Library/Application Support/Videos',
            'Library/Containers/com.apple.wallpaper.agent/Data/Library/Application Support/com.apple.wallpaper/aerials/videos')]
        with ThreadPoolExecutor() as pool:
            for (folder, size), (done, rows) in zip(cases, pool.map(click, cases)):
                with self.subTest(folder, size=size):
                    self.assertEqual(done.returncode, 0 if size > 1000 else 1, done.stdout)
                    self.assertEqual(f'{folder}/a b.mov' in rows['wallpaper'], size > 1000)

    def test_a_row_left_out_is_no_pass(self):
        done, rows = check('0')
        self.assertEqual(done.returncode, 2, done.stdout)
        self.assertNotIn('wallpaper', rows)

    def test_usage(self):
        for wait, changed in (('soon', {}), ('2', {'id': 'echo 501'})):
            self.assertEqual(check(wait, **changed)[0].returncode, 64)


if __name__ == '__main__':
    unittest.main()
