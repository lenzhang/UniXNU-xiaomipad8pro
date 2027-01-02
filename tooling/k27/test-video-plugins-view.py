#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2027 Leo Zhang.
"""The view that shows our VideoToolbox bundle to every sandbox (W-668): k27 0249's own lines on the host, against the folder the
userland plan installs the bundle in. 0074's native_gpu_addon_mount does the mount; here it only prints what it is asked for."""
from pathlib import Path
import subprocess
import sys
import tempfile
import tomllib
import unittest

ROOT = Path(__file__).resolve().parents[2]
PATCH, = (ROOT / 'patches/k27').glob('0249-*.patch')
LIBRARY, SYSTEM = '/Library/Video/Plug-Ins', '/System/Library/Video/Plug-Ins'   # the two folders VideoToolbox searches
HOST = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define NULLVP 0
typedef int proc_t, vnode_t;
typedef uint64_t user_addr_t;
static int installed, holds;
static int vfs_context_current(void) { return 0; }
static int vnode_lookup(const char *path, int flags, vnode_t *found, int context) {
	fprintf(stderr, "%s\n", path);
	if (!installed) return 2;
	holds++;
	*found = 1;
	return 0;
}
static void vnode_put(vnode_t v) { if (!v) abort(); holds--; }
static void native_gpu_addon_mount(proc_t p, user_addr_t scratch, user_addr_t offset, const char *source, size_t source_size,
    const char *point, size_t point_size, const char *visible, const char *own, volatile int *stage, volatile int *status) {
	printf("mount %#llx %zu %s %zu %s %s %s\n", (unsigned long long)offset, source_size, source, point_size, point, visible, own);
	*stage = 5;
	*status = 0;
}
BLOCK
int main(int argc, char **argv) {
	installed = atoi(argv[1]);
	native_video_plugins_prepare(0, 0);
	return holds;
}
'''


def added(text):
    return '\n'.join(line[1:] for line in text[text.index('+++ b/'):].splitlines()[1:] if line.startswith('+'))


class View(unittest.TestCase):
    def run_lines(self, text, installed):
        block = added(text)
        block = block[block.index('volatile int native_video_plugins_stage'):]
        block = block[:block.index('\n}') + 2]
        with tempfile.TemporaryDirectory(prefix='video-view-') as tmp:
            (Path(tmp) / 'host.c').write_text(HOST.replace('BLOCK', block))
            subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wno-unused-parameter', '-fsanitize=address,undefined', 'host.c', '-o', 'host'],
                           cwd=tmp, check=True)
            return subprocess.run([f'{tmp}/host', str(int(installed))], capture_output=True, text=True)

    def check(self, text):
        p = self.run_lines(text, True)
        self.assertEqual(p.returncode, 0, 'a vnode is kept')
        mount, line = p.stdout.splitlines()
        _, offset, source_size, source, point_size, point, visible, own = mount.split(' ')
        self.assertEqual((source, point), (LIBRARY, SYSTEM))
        self.assertEqual((int(source_size), int(point_size)), (len(source) + 1, len(point) + 1))
        self.assertEqual(line, 'piano-video-plugins: stage 5 status 0')
        # Apple's software HEVC decoder must still be there under the view, and the bundle the plan installs must show.
        self.assertEqual(visible, f'{SYSTEM}/VCPHEVC.bundle')
        plan = tomllib.loads((ROOT / 'configs/userland.toml').read_text())
        unit, = (u for u in plan['unit'] if u['name'] == 'piano-video-encoders')
        self.assertTrue(unit['default_on'])
        plist, = (f['dest'] for f in unit['file'] if f['dest'].endswith('/Info.plist'))
        self.assertEqual(p.stderr, plist + '\n')
        self.assertEqual(own, plist.replace(LIBRARY, SYSTEM, 1))
        p = self.run_lines(text, False)
        self.assertEqual((p.returncode, p.stdout), (0, 'piano-video-plugins: stage 0 status 2\n'), 'without our bundle there is no view')

    def test_view(self):
        self.check(PATCH.read_text())

    def test_mutants_fail(self):
        text = PATCH.read_text()
        for old, new in (('+\t\tvnode_put(probe);\n', ''), ('source, sizeof(source), point, sizeof(point)', 'point, sizeof(point), source, sizeof(source)'),
                         ('+\tif (error) {', '+\tif (0) {'), ('/PianoVideoEncoders.bundle/', '/PianoVideoEncoder.bundle/')):
            self.assertEqual(text.count(old), 1, old)
            with self.subTest(old), self.assertRaises(AssertionError):
                self.check(text.replace(old, new))

    def test_connected(self):
        # the last of native_gpu_addon_prepare: behind its boot argument, and after the Data volume and its firmlinks
        self.assertRegex(PATCH.read_text(), r'native_gpu_os_link_status\);\n\+\tnative_video_plugins_prepare\(p, scratch\);\n \}\n')


if __name__ == '__main__':
    unittest.main(argv=sys.argv, verbosity=1)
