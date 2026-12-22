#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host regressions for malformed evidence and standalone image manifests."""
import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

NATIVE = Path(__file__).resolve().parents[1]


def load(name):
    spec = importlib.util.spec_from_file_location(name, NATIVE / (name + '.py'))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def run(name, *args):
    return subprocess.run([sys.executable, str(NATIVE / (name + '.py')), *map(str, args)],
                          capture_output=True, text=True)


class Graders(unittest.TestCase):
    def test_gpu_incomplete_tables_cannot_pass_optimized_python(self):
        with tempfile.TemporaryDirectory() as tmp:
            capture = Path(tmp) / 'capture'
            lines = [
                *[f'R3a ARC {rail} present=1 count=2\nR3a ARC {rail} index=0 vlvl=0\nR3a ARC {rail} index=1 vlvl=100'
                  for rail in ('gfx', 'mx', 'cx')],
                'R3a GX 0 khz=0 gx=0 dep=ffffffff',
                *[f'R3a GX {i} khz={freq} gx=1000101 dep=ffffc1ff'
                  for i, freq in enumerate((160000, 222000, 342000, 389000, 443000, 525000,
                                            607000, 660000, 734000, 832000, 900000), 1)],
                'R3a CX 0 khz=0 vote=0',
                'R3a CX 1 khz=500000 vote=1000101',
                'R3a CX 2 khz=650000 vote=1000101',
                *[f'R3a BCM {i} addr=0 unit=1 width=1 vcd=0' for i in range(4)],
                *[f'R3a DDR {i} kbps=0 wait=4 words=0,0,{(1 << 30) + (4 if i >= 7 else 0):x}'
                  for i in range(12)],
            ]
            banner = 'C5-607-v1 full-table verified M1=49 GX12 CX3 M2=160'
            cmd = [sys.executable, '-O', str(NATIVE / 'check-gpu-qualification.py'), '--tables-only', str(capture)]
            for data, want in (('', 1), ('\n'.join(lines), 1), ('\n'.join([*lines, banner]), 0)):
                capture.write_text(data)
                result = subprocess.run(cmd, capture_output=True, text=True)
                self.assertEqual(result.returncode, want, result.stdout + result.stderr)
                self.assertIn('FAIL C5 evidence:' if want else 'PASS C5 table encoding', result.stdout)
                self.assertNotIn('Traceback', result.stderr)
            result = run('check-gpu-qualification', capture / 'missing')
            self.assertEqual(result.returncode, 1)
            self.assertNotIn('Traceback', result.stderr)

    def test_gpu_heartbeat_requires_unique_samples_and_covers_boundaries(self):
        gpu = load('check-gpu-qualification')
        records = [{'at-us': i * 1_000_000} for i in range(600)]
        self.assertEqual(len(gpu.heartbeat(records, 0, 600_000_000, 'test')), 600)
        for bad in ([records[0]] * 600, records[3:], records[:-3], records[:100] + records[103:]):
            with self.assertRaises(ValueError):
                gpu.heartbeat(bad, 0, 600_000_000, 'test')

    def test_mic_windows_require_all_phases_and_finite_times(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            measure = root / 'measure.py'
            measure.write_text('def read(pcm): return bytes(40 * 48000), 48000, 1\n'
                               'def metrics(*args): return {"tone_dbfs": -60}\n')
            report = root / 'report'
            report.write_text(json.dumps(dict(failures=[], file_onset=8, phases=[dict(carrier_amplitude=1)])))
            timeline = root / 'timeline'
            plays = [dict(event='play', phase=p, before=100 + i * 8, rc=0)
                     for i, p in enumerate(('unity', 'lower', 'mute', 'recover'))]
            silence = [dict(event='silence-start', at=93), dict(event='silence-end', at=99)]
            for rows, wanted in ((plays, 0), (plays[:1], 2),
                                 ([dict(plays[0], before=float('nan')), *plays[1:]], 2)):
                timeline.write_text('\n'.join(json.dumps(row) for row in silence + rows))
                result = run('check-mic-diag', 'windows', measure, root / 'pcm', timeline, report)
                self.assertEqual(result.returncode, wanted, result.stdout + result.stderr)

    def test_boot_timeline_empty_and_mixed_timestamps(self):
        with tempfile.TemporaryDirectory() as tmp:
            capture = Path(tmp) / 'capture'
            for data in (None, '', '  \n\t\n', '100.000\t\n', '9' * 400 + '.000\tbad timestamp'):
                if data is not None:
                    capture.write_text(data)
                result = run('boot-timeline', capture)
                self.assertEqual(result.returncode, 1)
                self.assertNotIn('Traceback', result.stderr)
            capture.write_text('console header\n100.000\tKernel boot args: fixture\n')
            result = run('boot-timeline', capture, '--xnu-start', '00:00:00')
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn('T from', result.stdout)
            result = run('boot-timeline', capture, '--xnu-start', '99:10:00')
            self.assertEqual(result.returncode, 1)
            self.assertNotIn('Traceback', result.stderr)

    def test_halt_timeout_ignores_platform_action_after_cut(self):
        halt = load('halt-trace-verdict')
        lines = [
            'piano-halt: PEHaltRestart type 1 at t=100 ms',
            "piano-halt: phase 'Notifying HaltRestart action handlers'",
            'piano-halt: IOPlatformHaltRestartAction -> first',
            'piano-halt: timed out after 30 s at t=30100 ms',
            'piano-halt: IOPlatformHaltRestartAction -> later',
        ]
        self.assertIn('action of first ', halt.verdict(lines)[1])
        with tempfile.TemporaryDirectory() as tmp:
            capture = Path(tmp) / 'capture'
            capture.touch()
            self.assertEqual(run('halt-trace-verdict', capture).returncode, 1)
            result = run('halt-trace-verdict', capture.with_name('missing'))
            self.assertEqual(result.returncode, 1)
            self.assertNotIn('Traceback', result.stderr)
        self.assertEqual(run('halt-trace-verdict', '--self-test').returncode, 0)


class RootManifest(unittest.TestCase):
    def test_output_failure_keeps_previous_layout(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            image = root / 'image'
            image.write_bytes(bytes(512))
            out = root / 'out'
            out.mkdir()
            (out / 'manifest.bin').mkdir()
            layout = out / 'layout.json'
            layout.write_text('previous layout')
            result = run('make-root-manifest', out, f'OS={image}')
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertEqual(layout.read_text(), 'previous layout')

    def test_v1_writer_matches_wire_layout(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            out = root / 'out'
            paths = [root / 'first=fixture.img', root / 'second.img']
            for i, path in enumerate(paths):
                path.write_bytes(bytes([i]) * 512)
            result = run('make-root-manifest', out, f'OS={paths[0]}', f'SystemOS={paths[1]}')
            self.assertEqual(result.returncode, 0, result.stderr)
            header = (out / 'manifest.bin').read_bytes()
            self.assertEqual(len(header), 4096)
            self.assertEqual(struct.unpack_from('<8sIIQ', header), (b'SHNGROOT', 1, 2, 3 << 20))
            self.assertEqual(header[4064:], hashlib.sha256(header[:4064]).digest())
            receipt = json.loads((out / 'layout.json').read_text())
            for i, name in enumerate(('OS', 'SystemOS')):
                offset = (i + 1) << 20
                sha = hashlib.sha256(paths[i].read_bytes()).digest()
                entry = struct.unpack_from('<32sQQII32s40s', header, 24 + 128*i)
                self.assertEqual(entry, (name.encode().ljust(32, b'\0'), offset, 512, 512, 1, sha, bytes(40)))
                self.assertEqual(receipt['windows'][i], dict(name=name, image=str(paths[i]), offset=offset,
                                                             size=512, sha256=sha.hex()))

    def test_rejects_layouts_the_v1_reader_cannot_use(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            good, empty, odd = (root / name for name in ('good', 'empty', 'odd'))
            good.write_bytes(bytes(512))
            empty.touch()
            odd.write_bytes(b'\0')
            for specs in ([], [f'={good}'], [f'OS={empty}'], [f'OS={odd}'], [str(good)], [f'OS={root}'],
                          [f'OS={good}', f'OS={good}'], [f'é={good}'], [f'OS\n={good}'],
                          [f'{n}={good}' for n in 'ABCDE']):
                with self.subTest(specs=specs):
                    out = root / 'out'
                    result = run('make-root-manifest', out, *specs)
                    self.assertNotEqual(result.returncode, 0, result.stdout)
                    self.assertNotIn('Traceback', result.stderr)
                    self.assertFalse((out / 'manifest.bin').exists())


if __name__ == '__main__':
    unittest.main()
