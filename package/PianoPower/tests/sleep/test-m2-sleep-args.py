# SPDX-License-Identifier: GPL-2.0-or-later
"""Check actual M2 builder and isolate the sole intentional token delta."""
from pathlib import Path
import subprocess
import unittest
import os

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

root = Path(__file__).resolve().parents[4]
builder = 'tooling/k273/m2-sleep-args.py'

# GitHub #65: the three VT encoder switches the installed line now carries (the VT hardware encoder, UU remote).
ADDED = ('piano-video-enc=1', 'piano-video-vt-enc=1', 'piano-video-enc-hevc=1')

DROPPED = ('piano-sensors-rotate', 'piano-sensors-accel-cover', 'piano-sensors-extra', 'piano-sensors-accel-batch',
           # no reader since k27 0205-0207
           'piano-sleep-cancel', 'piano-sleep-rpmh', 'piano-gpu-sleep-ddr', 'piano-sleep-usb', 'piano-rsc-irq',
           'native-ufs-suspend', 'native-ufs-suspend-cancel', 'piano-gpu-suspend-cancel',
           # left to the drivers' defaults on the trunk before that
           'piano-policy-lid-sleep-ac', 'piano-wifi-en0', 'piano-wifi-sheng', 'piano-gpu-hang-ms',
           'piano-dpu-clean-skip', 'piano-dpu-clean-threads', 'piano-touch-native', 'piano-touch-pinch',
           'piano-wifi-tx-reserve', 'piano-audio-idle', 'piano-video-resumes', 'piano-video-unload')


def build(text):
    env = {'__file__': str(root / builder), '__name__': 'profile'}
    exec(compile(text, builder, 'exec'), env)
    return env['build']()


def baseline_rev():
    local = '70e96a37481e80142f6baa26d2529f3dd6167c09'
    public = '7d24ff4affbd0cb4f5c953fdfd5f5aaef196a480'
    r = subprocess.run(['git', 'merge-base', '--is-ancestor', local, 'HEAD'], cwd=root, env=GIT_ENV, stderr=subprocess.DEVNULL)
    return local if r.returncode == 0 else public


class Profile(unittest.TestCase):
    def test_mask(self):
        before = build(subprocess.check_output(['git', 'show', f'{baseline_rev()}:' + builder],
                                               cwd=root, text=True, env=GIT_ENV))
        after = build((root / builder).read_text())
        for a in (before, after):
            self.assertIn('piano-sleep-poll=100', a[0].split())
            self.assertIn('piano-sleep-sched=1', a[0].split())
        self.assertIn('piano-sleep-wake=23', after[0].split())
        wanted = dict(arg.partition('=')[::2] for arg in before[0].split())
        wanted['piano-sleep-wake'] = '23'
        wanted['piano-gpu-dcvs-min'] = '342'
        for name in DROPPED:   # W-031: the daily line leaves the sensor rates to the drivers; k27 0205-0207
            wanted.pop(name, None)
        for token in ADDED:
            wanted[token.partition('=')[0]] = token.partition('=')[2]
        self.assertEqual(wanted, dict(arg.partition('=')[::2] for arg in after[0].split()))
        self.assertEqual(after[1], before[1])
        for a, b in ((before[0], after[0]), (before[2], after[2])):
            old, new = [t for t in a.split() if t.partition('=')[0] not in DROPPED], b.split()
            old.remove('piano-sleep-wake=19')
            new.remove('piano-sleep-wake=23')
            old.remove('piano-gpu-dcvs-min=222')
            new.remove('piano-gpu-dcvs-min=342')
            for token in ADDED:
                new.remove(token)
            self.assertEqual(old, new)
        old = dict(before[3]['builder'])
        old['--arg'] = [a for a in old['--arg'] if a.partition('=')[0] not in DROPPED]
        old['--drop-arg'] = [name for name in old['--drop-arg'] if name not in DROPPED]
        new = dict(after[3]['builder'])
        new['--arg'] = list(new['--arg'])
        new['--arg'].remove('piano-sleep-wake=23')
        new['--arg'].remove('piano-gpu-dcvs-min=342')
        new['--drop-arg'] = [name for name in new['--drop-arg'] if name not in DROPPED]
        self.assertEqual(old, new)


if __name__ == '__main__':
    unittest.main()
