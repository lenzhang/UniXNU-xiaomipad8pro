#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2027 Leo Zhang.
"""Where programs get the graphics driver from (W-581): the kernel's views (k27 0074, the patch's own lines on the host) over the
files the stager writes (stage.py gpu_app2_layer), for each pair of an old or new kernel and old or new files. An old kernel, 1.3.7's or
a test build's, has 0074 without native_gpu_os_prepare: only its view of the App cryptex.

Names are looked up in a model of the union views: the newest view that has the name wins, and a link starts again at the top."""
import importlib.util
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
PATCH, = (ROOT / 'patches/k27').glob('0074-*.patch')
sys.path.insert(0, str(ROOT / 'tooling/userland'))
spec = importlib.util.spec_from_file_location('stage', ROOT / 'tooling/userland/stage.py')
stage = importlib.util.module_from_spec(spec)
spec.loader.exec_module(stage)

NAME = 'NativeAdrenoMetal6'
PARTS = ('NativeAdrenoMetal', 'libpiano_a830_compiler.dylib', 'libpiano_a830_direct.dylib')
EXT = '/System/Library/Extensions'
APP = '/System/Volumes/Preboot/Cryptexes/App/System/Library'
OS = '/System/Volumes/Preboot/Cryptexes/OS/System/Library'
INSIDE = f'{NAME}.bundle/Contents/MacOS'

HOST = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define VNODE_LOOKUP_NOFOLLOW 1
#define NULLVP 0
typedef int proc_t, vnode_t;
typedef uint64_t user_addr_t;
static int cryptex, has_link, shows, holds, mounts;	/* cryptex: 0 no Cryptexes/OS, 1 a folder, 2 a link to / */
static volatile int native_gpu_os_stage, native_gpu_os_status = -1, native_gpu_os_link_stage, native_gpu_os_link_status = -1;
static int vfs_context_current(void) { return 0; }
static int vnode_lookup(const char *path, int flags, vnode_t *found, int context) {
	int there = strcmp(path, "/System/Volumes/Preboot/Cryptexes/OS") ? has_link : cryptex;
	if (flags != VNODE_LOOKUP_NOFOLLOW) abort();	/* the bundle's link leads nowhere before the first view */
	fprintf(stderr, "%s\n", path);
	if (!there) return 2;
	holds++;
	*found = there;
	return 0;
}
static int vnode_isdir(vnode_t v) { return v == 1; }
static void vnode_put(vnode_t v) { if (!v) abort(); holds--; }
static void native_gpu_addon_mount(proc_t p, user_addr_t scratch, user_addr_t offset, const char *source, size_t source_size,
    const char *point, size_t point_size, const char *visible, const char *own, volatile int *stage, volatile int *status) {
	printf("%#llx %zu %s %zu %s %s %s\n", (unsigned long long)offset, source_size, source, point_size, point, visible, own);
	*stage = ++mounts == 1 ? shows : 5;
}
BLOCK
int main(int argc, char **argv) {
	cryptex = atoi(argv[1]); has_link = atoi(argv[2]); shows = atoi(argv[3]);
	native_gpu_os_prepare(0, 0);
	return holds;
}
'''


class Tablet:
    """A root with the system's folders and the driver's files, and the views a kernel mounted."""
    def __init__(self, root, link=True, files=PARTS):
        self.root, self.views = Path(root), []
        for folder in (f'{OS}/Frameworks/WebKit.framework', f'{APP}/LaunchAgents', f'{EXT}/AGXMetalA10.bundle'):
            (self.root / folder[1:]).mkdir(parents=True)
        bundle = [('Contents/Info.plist', b'<plist/>'), *((f'Contents/MacOS/{part}', stage.MACHO + part.encode()) for part in files)]
        for f, data in stage.gpu_app2_layer('gpu', NAME, bundle):
            if not link and f'/{stage.GPU_OS_LINKS}/' in f['dest']:
                continue
            path = self.root / f['dest'][1:]
            path.parent.mkdir(parents=True, exist_ok=True)
            path.symlink_to(data.decode()) if f['kind'] == 'link' else path.write_bytes(data)
        self.mount('/private/var/ngpu/addons', EXT)
        text = PATCH.read_text()
        self.mount(*(re.search(rf' {which}\[\] = "(/[^"]*/Library|/private/[^"]*/app-library)"', text)[1]
                     for which in ('app_source', 'app_point')))

    def mount(self, source, point):
        self.views.append((source, point))

    def there(self, path):
        """The file that PATH, without links in it, shows."""
        for source, point in reversed(self.views):
            if path == point or path.startswith(point + '/'):
                if os.path.lexists(backing := f'{self.root}{source}{path[len(point):]}'):
                    return backing
        return f'{self.root}{path}' if os.path.lexists(f'{self.root}{path}') else None

    def real(self, path):
        """What dyld calls the image at PATH; None when a link leads nowhere."""
        done, left = '', path.split('/')[1:]
        for _ in range(200):
            if not left:
                return done
            done, left = f'{done}/{left[0]}', left[1:]
            if (file := self.there(done)) is None:
                return None
            if os.path.islink(file):
                done, left = '', os.readlink(file).split('/')[1:] + left
        raise AssertionError('links without an end')


class Views(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory(prefix='gpu-os-')
        cls.addClassCleanup(temp.cleanup)
        cls.tmp = Path(temp.name)
        cls.host = cls.build(PATCH.read_text(), 'host')

    @classmethod
    def build(cls, text, name):
        added = '\n'.join(line[1:] for line in text[text.index('+++ b/'):].splitlines()[1:] if line.startswith('+'))
        block = added[added.index('#define NATIVE_GPU_BUNDLE'):]
        block = block[:block.index('\n}') + 2]
        (cls.tmp / f'{name}.c').write_text(HOST.replace('BLOCK', block))
        subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wno-unused-parameter', '-fsanitize=address,undefined', f'{name}.c', '-o', name],
                       cwd=cls.tmp, check=True)
        return cls.tmp / name

    def start(self, pad, cryptex=1):
        """The new kernel's part. Returns the views native_gpu_os_prepare mounted, as [(offset, source, point, visible, own)]."""
        link = pad.there(f'/private/var/ngpu/app-library/FrameworksInOS/{NAME}.bundle') is not None
        for shows in (5, 4):
            p = subprocess.run([self.host, *map(str, (cryptex, int(link), shows))], capture_output=True, text=True)
            self.assertEqual(p.returncode, 0, 'a vnode is kept\n' + p.stderr)
            views = []
            for line in p.stdout.splitlines():
                offset, source_size, source, point_size, point, visible, own = line.split(' ')
                self.assertEqual((int(source_size), int(point_size)), (len(source) + 1, len(point) + 1))
                self.assertLess(0x20 + len(point), 0x100, 'the point ends before the source')
                views.append((int(offset, 16), source, point, visible, own))
            if not views:
                return views
            before = len(pad.views)
            pad.mount(*views[0][1:3])
            if all(pad.real(path) for path in views[0][3:]):    # stage 5, as native_gpu_addon_mount finds it
                for view in views[1:]:
                    pad.mount(*view[1:3])
                return views
            if shows == 4:
                self.assertEqual(len(views), 1, 'no second view over a first one that does not show the driver')
                return views
            del pad.views[before:]

    def places(self, pad):
        """Where each image comes from, by every path that leads to it; the compiler as the driver looks for it."""
        found = set()
        for part in PARTS:
            for way in (EXT, f'{APP}/Frameworks'):
                real = pad.real(f'{way}/{INSIDE}/{part}')
                self.assertIsNotNone(real, f'{way}: {part}')
                found.add(real.removesuffix(f'/{INSIDE}/{part}'))
        beside = pad.real(f'{EXT}/{INSIDE}/{PARTS[2]}').rpartition('/')[0] + '/' + PARTS[1]
        # DirectCompilerService.inc directTargetPluginPath: the same file on the same mount, or Metal's compiler service aborts
        self.assertEqual(pad.real(beside), pad.real(f'{EXT}/{INSIDE}/{PARTS[1]}'))
        return found

    def tablet(self, **how):
        temp = tempfile.TemporaryDirectory(dir=self.tmp)
        self.addCleanup(temp.cleanup)
        return Tablet(temp.name, **how)

    def test_each_kernel_agrees_with_each_set_of_files(self):
        app, os_ = f'{APP}/Frameworks', f'{OS}/Frameworks'
        pad = self.tablet()
        self.assertEqual([view[0] for view in self.start(pad)], [0x400, 0x600])
        self.assertEqual(self.places(pad), {os_}, 'one place, whichever way')
        self.assertTrue(pad.real(f'{os_}/WebKit.framework') and pad.real(f'{APP}/LaunchAgents'))

        pad = self.tablet(link=False)                       # an update's first start: the new kernel, the old files
        self.assertEqual(self.start(pad), [])
        self.assertEqual(self.places(pad), {app})
        self.assertIsNone(pad.real(f'{os_}/{NAME}.bundle'))

        pad = self.tablet()                                 # a rollback's start: the old kernel, the new files
        self.assertEqual(self.places(pad), {app})
        pad = self.tablet(link=False)
        self.assertEqual(self.places(pad), {app})

    def test_keeps_the_old_place(self):
        pad = self.tablet()
        self.assertEqual(self.start(pad, cryptex=2), [], 'an older system disk: Cryptexes/OS is a link to /')
        self.assertEqual(self.start(pad, cryptex=0), [], 'no OS cryptex')
        self.assertEqual(self.places(pad), {f'{APP}/Frameworks'})
        os.unlink(pad.root / f'private/var/ngpu/addons/{NAME}.bundle/Contents/Info.plist')
        os.unlink(pad.root / f'private/var/ngpu/app-library/Frameworks/{NAME}.bundle/Contents/Info.plist')    # a cut in the middle
        self.assertEqual(len(self.start(pad)), 1)
        self.assertEqual({pad.real(f'{APP}/Frameworks/{INSIDE}/{part}') for part in PARTS},
                         {f'{APP}/Frameworks/{INSIDE}/{part}' for part in PARTS})

    def test_mutants_fail(self):
        text, host = PATCH.read_text(), type(self).host
        for number, (old, new) in enumerate((
                ('+\tif (!folder) {', '+\tif (0) {'), ('if (native_gpu_os_stage != 5) {', 'if (0) {'),
                ('links[] = "/private/var/ngpu/app-library/FrameworksInOS"', 'links[] = "/private/var/ngpu/addons"'),
                ('+\tfolder = vnode_isdir(probe);\n+\tvnode_put(probe);\n', '+\tfolder = vnode_isdir(probe);\n'),
                ('p, scratch, 0x600, links', 'p, scratch, 0x400, links'))):
            self.assertEqual(text.count(old), 1, old)
            type(self).host = self.build(text.replace(old, new), f'mutant{number}')
            try:
                with self.subTest(old), self.assertRaises(AssertionError):
                    self.test_each_kernel_agrees_with_each_set_of_files()
                    self.test_keeps_the_old_place()
            finally:
                type(self).host = host

    def test_connected(self):
        text = PATCH.read_text()
        # after the App cryptex's view, and only over one that shows the driver
        self.assertRegex(text, r'&native_gpu_addon3_stage, &native_gpu_addon3_status\);\n'
                               r'\+\tif \(native_gpu_addon3_stage == 5\) \{\n\+\t\tnative_gpu_os_prepare\(p, scratch\);\n\+\t\}\n')
        self.assertEqual((stage.GPU_APP_POINT, stage.GPU_OS_POINT), (APP, OS))
        self.assertIn(f'"{stage.GPU_APP_LIBRARY}/{stage.GPU_OS_LINKS}"', text)
        # the bundle's name comes from the driver's interface (test-plugin-name.py holds 0074 to it)
        self.assertIn(f'#define NATIVE_GPU_BUNDLE "/{NAME}.bundle"', text)


if __name__ == '__main__':
    unittest.main()
