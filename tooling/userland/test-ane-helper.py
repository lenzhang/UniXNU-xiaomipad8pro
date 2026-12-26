#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""W-230. Test PianoHelper scheduling and staging in a host scratch tree.
Run after composing configs/userland.toml and startup-jobs/tasks.h. No installer,
launchd session, device build, signing or real process signalling is involved.
"""
import hashlib
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest
from unittest.mock import patch

import stage

JOBS = Path(__file__).resolve().parent / 'startup-jobs'
UNIT = 'piano-ane-helper'
LABEL = 'com.unixnu.piano-aned-helper'
PROGRAM = '/usr/local/libexec/piano-aned-helper'
SOURCE = 'tooling/native/npu/anehelper/anehelper_main.c'
LOG = '/private/var/log/piano-aned-helper.log'


def payload(tag):
    """Synthetic Mach-O records for the stager's CDHash reader, never executable."""
    directory = struct.pack('>II29xB', 0xfade0c02, 38 + len(tag), 2) + tag
    blob = struct.pack('>IIIII', 0xfade0cc0, 20 + len(directory), 1, 0, 20) + directory
    data = struct.pack('<I12xII8xIIII', 0xfeedfacf, 1, 16, 0x1d, 16, 48, len(blob)) + blob
    return data, hashlib.sha256(directory).hexdigest()[:40]


# Exercise the actual scheduler with synthetic exits, times and process IDs.
# Only refresh() reads the filesystem, using an executable path inside the fixture.
SCHEDULER = r'''
#include <assert.h>
#define main supervisor
#include "PianoHelper.c"
#undef main

int main(int argc, char **argv) {
    assert(argc == 2);
    const struct Task *row = NULL;
    for (size_t i = 0; i < COUNT(tasks); i++)
        if (!strcmp(tasks[i].label, "com.unixnu.piano-aned-helper")) {
            assert(!row);
            row = &tasks[i];
        }
    assert(row && row->scope == SYSTEM && row->flags == (AT_LOAD | ON_FAILURE));
    assert(row->throttle == 60 && row->stop == 5 && !row->argv[1]);
    printf("%s\n%s\n", row->argv[0], row->error);
    struct Task task = *row;
    task.payload = argv[1];
    struct Child c = {.pending = true};
    refresh(&task, &c, true, 0);
    assert(c.available && next_start(&c) == 0);
    for (uint64_t t = 0; t < 180 * NS; t += 60 * NS) {
        started(&task, &c, t);
        c.pid = 123;
        assert(next_start(&c) == UINT64_MAX);
        finished(&task, &c, true);
        assert(next_start(&c) == t + 60 * NS);
    }
    started(&task, &c, 180 * NS);
    finished(&task, &c, false);
    assert(next_start(&c) == UINT64_MAX);
    refresh(&task, &c, false, 181 * NS);
    assert(next_start(&c) == UINT64_MAX);
    // The same update notification as install.sh. Only a changed program re-arms it.
    struct timespec times[2] = {{.tv_sec = 1}, {.tv_sec = 1}};
    assert(!utimensat(AT_FDCWD, argv[1], times, 0));
    refresh(&task, &c, false, 182 * NS);
    assert(next_start(&c) == 0);
    assert(!unlink(argv[1]));
    refresh(&task, &c, false, 183 * NS);
    assert(!c.available);
}
'''


class Helper(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.plan = stage.load_manifest(stage.D / 'configs/userland.toml')
        units = [u for u in cls.plan['units'] if u['name'] == UNIT]
        if not units and LABEL not in (JOBS / 'tasks.h').read_text():
            raise unittest.SkipTest('requires W-230 composer hunks in configs/userland.toml and tasks.h')
        cls.unit, = units
        cls.file, = cls.unit['files']

    def test_only_the_inert_program_is_staged(self):
        self.assertTrue(self.unit['on'] and self.unit['default_on'] and not self.unit['planned'])
        f = self.file
        self.assertEqual((f['kind'], f['dest'], f['mode'], f['owner']), ('file', PROGRAM, '0755', 'root:wheel'))
        self.assertEqual((f['build'], f['sources'], f['arch'], f['trust']), ('cc', [SOURCE], 'arm64', True))
        self.assertIn('package/PianoAne/PianoAneControl.h', f['inputs'])
        self.assertTrue({'IOKit', 'CoreFoundation'} <= set(f['frameworks']))
        subprocess.run(['clang', '-Wall', '-Wextra', '-Werror', '-fsyntax-only', *f['cflags'], *f['sources']],
                       cwd=stage.D, check=True, timeout=30)
        jobs = [f['dest'] for u in self.plan['units'] for f in u['files'] if stage.view_job(f['dest'])]
        self.assertFalse(any(LABEL in job for job in jobs))
        self.assertTrue(any(job.endswith('/com.unixnu.piano-system.plist') for job in jobs))

    def test_restart_throttle_clean_stop_and_refresh(self):
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / 'scheduler'
            scratch = Path(folder) / 'program'
            scratch.write_bytes(b'fixture')
            subprocess.run(['clang', '-Wall', '-Wextra', '-Werror', '-I', JOBS, '-x', 'c', '-', '-o', exe],
                           input=SCHEDULER, text=True, check=True, timeout=30)
            self.assertEqual(subprocess.check_output([exe, scratch], text=True, timeout=5).splitlines(), [PROGRAM, LOG])

    def stage_version(self, root, version):
        plan = dict(self.plan, units=[self.unit] if version else [])
        obj = root / 'fixture'
        data, cdhash = payload(version)
        obj.write_bytes(data)
        with patch.object(stage, 'build_file', return_value=obj):
            built = stage.build_all(plan, root / 'build')
        if version:
            self.assertEqual(built[0][0]['cdhash'], cdhash)
        tree = stage.staging_tree(plan, built)
        folder = root / 'stage'
        stage.sync_tree(folder, tree)
        rows, files = stage.read_staging(folder)
        if version:
            row, = rows
            self.assertEqual(row[:6], [UNIT, 'file', '1', '0755', 'root', 'wheel'])
            self.assertEqual(row[8], PROGRAM)
            self.assertEqual(files[row[7]], data)
            self.assertEqual((folder / row[7]).stat().st_mode & 0o777, 0o755)
        else:
            self.assertFalse(rows)
            self.assertFalse((folder / 'files' / UNIT).exists())
        return files

    def test_stage_update_rollback_removal(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            empty = self.stage_version(root, b'')
            old = self.stage_version(root, b'old')
            new = self.stage_version(root, b'new')
            self.assertNotEqual(old['manifest.tsv'], new['manifest.tsv'])
            self.assertEqual(self.stage_version(root, b'old'), old)
            self.assertEqual(self.stage_version(root, b''), empty)

    def test_changed_payload_is_detected_on_readback(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            self.stage_version(root, b'one')
            (root / 'stage/files' / UNIT / Path(PROGRAM).name).write_bytes(b'changed')
            with self.assertRaisesRegex(SystemExit, 'sha256'):
                stage.read_staging(root / 'stage')


if __name__ == '__main__':
    unittest.main()
