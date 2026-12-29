#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The Linux lane's own tools, tested on any computer: no Docker, no Xcode, no private file. test-hand-over.py has the Mac's half."""
import hashlib
import importlib.machinery
import importlib.util
import json
import os
import plistlib
import re
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]


def load(name, path):
    loader = importlib.machinery.SourceFileLoader(name, str(path))
    module = importlib.util.module_from_spec(importlib.util.spec_from_loader(name, loader))
    loader.exec_module(module)
    return module


TOOL = load('apple_tool', HERE / 'apple-tool')
# How build-native-kext.py calls the compiler for PianoBacklight.cpp (the recipe of XNU's IOPlatformExpert.cpp, shortened).
KEXT = ['--driver-mode=g++', '-target', 'arm64e-apple-ios27.0', '-isysroot', '/SDK', '-Xclang', '-clang-vendor-feature=+disableNonDependentMemberExprInCurrentInstantiation',
        '-mno-implicit-sme', '-Xclang', '-fno-odr-hash-protocols', '-mkernel', '-fapple-kext', '-O2', '-nostdinc', '-DAPPLE', '-DKERNEL', '-DPIANO_KEXT_NAME="PianoBacklight"',
        '-I', '/sdk/headers', '-I', 'package/PianoBacklight', '-Xclang', '-mllvm', '-Xclang', '-foo', '-c', 'package/PianoBacklight/PianoBacklight.cpp', '-o', 'x.o']


class Tools(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.top = Path(self.tmp.name)
        self.bin = self.top / 'bin'
        self.bin.mkdir()
        for name in ('clang', 'clang++', 'xcrun', 'xcodebuild', 'iig', 'plutil', 'ditto', 'cc', 'gcc'):
            (self.bin / name).symlink_to(HERE / 'apple-tool')
        for folder, version in (('iPhoneOS.sdk', '27.3'), ('MacOSX.sdk', '27.3.1')):
            (self.top / 'sdk' / folder).mkdir(parents=True)
            (self.top / 'sdk' / folder / 'SDKSettings.json').write_text(json.dumps({'Version': version}))
        self.program(self.top / 'llvm/clang', 'printf "%s\\n" "$@"')
        self.env = {'PATH': os.environ['PATH'], 'CROSS_LLVM': str(self.top / 'llvm'), 'CROSS_CCTOOLS': str(self.top / 'cct'),
                    'CROSS_SDKS': str(self.top / 'sdk'), 'CROSS_IIG': str(self.top / 'iig')}

    def program(self, path, text):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(f'#!/bin/sh\n{text}\n')
        path.chmod(0o755)

    def run_tool(self, name, *args, ok=True):
        done = subprocess.run([self.bin / name, *args], capture_output=True, text=True, env=self.env)
        self.assertEqual(done.returncode == 0, ok, done.stderr)
        return done.stdout if ok else done.stderr

    def compile(self, subtype, *args, kind=1, ok=True):
        """The arguments upstream clang gets for ARGS, where it writes an object of SUBTYPE to x.o."""
        (self.top / 'made').write_bytes(struct.pack('<8I', 0xfeedfacf, 0x0100000c, subtype, kind, 0, 0, 0, 0) + b'rest')
        self.program(self.top / 'llvm/clang', f'cp {self.top}/made {self.top}/x.o; printf "%s\\n" "$@"')
        got = self.run_tool('clang', *(str(self.top / 'x.o') if a == 'x.o' else a for a in args), ok=ok)
        return [a.replace(str(self.top / 'x.o'), 'x.o') for a in got.splitlines()]

    def test_a_kernel_object_has_the_kernels_signing_abi(self):
        """The linker copies the mark of the objects to the kernel, and the boot loader refuses a kernel without it."""
        kernel, plain = ('-target', 'arm64e-apple-ios27.0', '-mkernel'), ('-target', 'arm64e-apple-ios27.0')
        for args, before, after in (((*kernel, '-c', 'a.c', '-o', 'x.o'), 0x80000002, 0xc0000002), ((*kernel, '-c', 'a.s', '-o', 'x.o'), 0xc0000002, 0xc0000002),
                                    (('-arch', 'arm64e', '-fapple-kext', '-c', 'a.c', '-o', 'x.o'), 0x80000002, 0xc0000002),
                                    (('--target=arm64e-apple-ios27.0', '-mkernel', '-c', 'a.c', '-o', 'x.o'), 0x80000002, 0xc0000002),
                                    ((*plain, '-c', 'a.c', '-o', 'x.o'), 0x80000002, 0x80000002), ((*kernel, 'a.o', '-o', 'x.o'), 0x80000002, 0x80000002)):
            with self.subTest(args=args, before=before):
                self.compile(before, *args)
                made = (self.top / 'x.o').read_bytes()
                self.assertEqual((struct.unpack_from('<I', made, 8)[0], made[12:]), (after, (self.top / 'made').read_bytes()[12:]))
        for subtype, kind in ((0, 1), (2, 1), (0x80000002, 2)):
            self.compile(subtype, *kernel, '-c', 'a.c', '-o', 'x.o', kind=kind, ok=False)
        # XNU's own rules name no output: a.o in the current folder
        self.program(self.top / 'llvm/clang', f'cp {self.top}/made a.o')
        for sources, rc, mark in ((['/src/a.c'], 0, 0xc0000002), (['/src/a.s'], 0, 0xc0000002), (['/src/a.c', '/src/b.c'], 1, None)):
            (self.top / 'a.o').unlink(missing_ok=True)
            (self.top / 'made').write_bytes(struct.pack('<8I', 0xfeedfacf, 0x0100000c, 0x80000002, 1, 0, 0, 0, 0))
            done = subprocess.run([self.bin / 'clang', *kernel, '-c', '-MF', 'a.d', *sources], env=self.env, cwd=self.top, capture_output=True, text=True)
            self.assertEqual((done.returncode, 'without -o' in done.stderr), (rc, rc != 0), done.stderr)
            if mark:
                self.assertEqual(struct.unpack_from('<I', (self.top / 'a.o').read_bytes(), 8)[0], mark)
        self.program(self.top / 'llvm/clang', 'exit 3')
        self.assertEqual(subprocess.run([self.bin / 'clang', *kernel, '-c', 'a.c', '-o', 'x.o'], env=self.env, cwd=self.top).returncode, 3)

    def test_a_recorded_call_can_be_repeated(self):
        """The platform archives and kexts are compiled by the kernel's recipes: through this program, with nothing said twice."""
        once = TOOL.clang_arguments(['-target', 'arm64e-apple-ios27.0', '-mkernel', '-march=armv8.5a+crypto', '-c', 'a.c', '-o', 'a.o'])
        self.assertEqual(sorted(TOOL.clang_arguments(once)), sorted(once))
        self.assertEqual(once.count(TOOL.KERNEL_ABI[-1]), 1)
        self.assertNotIn('-D__ARM_ARCH_8_2__=1', TOOL.clang_arguments([*once, '-march=armv8.1-a']))
        recipe = self.top / 'x.json'
        recipe.write_text('{ "directory": "/d", "file": "a.c", "output": "a.o", "arguments": ["/usr/lib/llvm-21/bin/clang", "-xc", "a.c"]},\n')
        self.compile(0x80000002, '-target', 'arm64e-apple-ios27.0', '-mkernel', '-MJ', str(recipe), '-c', 'a.c', '-o', 'x.o')
        self.assertEqual(json.JSONDecoder().raw_decode(recipe.read_text())[0]['arguments'], [str(self.bin / 'clang'), '-xc', 'a.c'])

    def test_xnus_architecture_switches(self):
        def minors(*args):
            return [int(a.split('_')[5]) for a in TOOL.clang_arguments(['-target', 'arm64e-apple-ios27.0', *args, 'a.c']) if a.startswith('-D__ARM_ARCH_8_')]
        self.assertEqual(minors('-march=armv8.5a+crypto'), [2, 3, 4, 5])       # XNU's own
        self.assertEqual(minors('-march=armv8.5a+crypto', '-march=armv8.1-a'), [])     # copyio.o, pcb.o
        self.assertEqual(minors(), [2, 3])
        for unknown in ('-mcpu=apple-a14', '-march=native'):
            self.assertRaises(TOOL.Unsupported, minors, unknown)

    def test_a_kext_compiles_with_the_macs_sources_and_defines(self):
        got = self.compile(TOOL.ARM64E_USER, *KEXT)
        left_out = ['-Xclang', '-clang-vendor-feature=+disableNonDependentMemberExprInCurrentInstantiation', '-mno-implicit-sme', '-Xclang', '-fno-odr-hash-protocols']
        want = [a for a in KEXT if a not in left_out or a == '-Xclang']
        for _ in range(2):
            want.remove('-Xclang')
        self.assertEqual(sorted(got), sorted(want + ['-D__ARM_ARCH_8_2__=1', '-D__ARM_ARCH_8_3__=1'] + TOOL.KERNEL_ABI))
        order = [a for a in got if a.startswith(('-D', '-I', '/', 'package'))]
        self.assertEqual(order[:-4], [a for a in KEXT if a.startswith(('-D', '-I', '/', 'package'))])

    def test_the_kernels_pointer_signing_only_for_kernel_code(self):
        self.assertIn('-fptrauth-function-pointer-type-discrimination', TOOL.clang_arguments(['-target', 'arm64e-apple-ios27.0', '-mkernel', 'a.c']))
        self.assertNotIn('-fptrauth-function-pointer-type-discrimination', TOOL.clang_arguments(['-target', 'arm64e-apple-ios27.0', 'a.c']))
        self.assertEqual(TOOL.clang_arguments(['-arch', 'arm64e', 'a.c'])[:2], ['-target', 'arm64e-apple-ios'])

    def test_a_host_test_compiles_as_on_a_mac(self):
        args = ['-std=c++20', '-Wall', '-Werror', 'x.cpp', '-o', 'x']
        self.assertEqual(TOOL.clang_arguments(args, 'clang++'), args + TOOL.HOST + TOOL.HOST_INCLUDE + ['-stdlib=libc++', '-lcrypto'])
        self.assertEqual(TOOL.clang_arguments(['x.o', '-o', 'x']), ['x.o', '-o', 'x', '-lcrypto'])
        got = self.run_tool('clang', '-c', 'x.c').splitlines()
        self.assertEqual((got[:2], got[-2:]), (['-c', 'x.c'], ['-idirafter', str(self.top / 'include')]))

    def test_commoncrypto_on_openssl_gives_the_macs_digests(self):
        """On Linux against libcrypto; on a Mac the header's names go to a stand-in for it."""
        source = self.top / 'x.c'
        source.write_text('''#include <CommonCrypto/CommonDigest.h>
#include <stdio.h>
int main(void) { unsigned char d[64]; CC_SHA512_CTX c; CC_SHA512_Init(&c); CC_SHA512_Update(&c, "ab", 2); CC_SHA512_Update(&c, "c", 1);
  CC_SHA512_Final(d, &c); for (int i = 0; i < 64; i++) printf("%02x", d[i]); CC_SHA256("abc", 3, d); for (int i = 0; i < 32; i++) printf("%02x", d[i]); }
''')
        libraries = ['-lcrypto']
        if sys.platform == 'darwin':
            (self.top / 'crypto.c').write_text('''#include <CommonCrypto/CommonDigest.h>
int a(CC_SHA512_CTX *c) __asm__("SHA512_Init"); int a(CC_SHA512_CTX *c) { return CC_SHA512_Init(c); }
int b(CC_SHA512_CTX *c, const void *p, unsigned long n) __asm__("SHA512_Update"); int b(CC_SHA512_CTX *c, const void *p, unsigned long n) { return CC_SHA512_Update(c, p, (CC_LONG)n); }
int e(unsigned char *d, CC_SHA512_CTX *c) __asm__("SHA512_Final"); int e(unsigned char *d, CC_SHA512_CTX *c) { return CC_SHA512_Final(d, c); }
unsigned char *f(const void *p, unsigned long n, unsigned char *d) __asm__("SHA256"); unsigned char *f(const void *p, unsigned long n, unsigned char *d) { return CC_SHA256(p, (CC_LONG)n, d); }
''')
            subprocess.run(['cc', '-Wno-deprecated-declarations', '-c', self.top / 'crypto.c', '-o', self.top / 'crypto.o'], check=True)
            libraries = [self.top / 'crypto.o']
        subprocess.run(['cc', '-Wall', '-Werror', '-I', HERE / 'include', source, '-o', self.top / 'x', *libraries], check=True)
        out = subprocess.check_output([self.top / 'x'], text=True)
        self.assertEqual(out, hashlib.sha512(b'abc').hexdigest() + hashlib.sha256(b'abc').hexdigest())

    def test_xcrun_answers_for_both_sdks(self):
        self.assertEqual(self.run_tool('xcrun', '-sdk', 'macosx', '--show-sdk-path').strip(), str(self.top / 'sdk/MacOSX.sdk'))
        self.assertEqual(self.run_tool('xcrun', '-sdk', 'iphoneos', '-show-sdk-version').strip(), '27.3')
        self.assertEqual(self.run_tool('xcrun', '--find', 'clang').strip(), str(self.bin / 'clang'))
        self.assertEqual(self.run_tool('xcrun', '-sdk', 'macosx', '-find', 'libtool').strip(), str(self.top / 'cct/aarch64-apple-darwin-libtool'))

    def test_what_linux_does_not_have_stops_the_build(self):
        for name, *args in (('xcrun', 'metal', 'x.metal'), ('xcrun', '--find', 'codesign'), ('xcrun', '-sdk', 'watchos', '--show-sdk-path'),
                            ('xcodebuild', 'install', '-target', 'libsystem'), ('plutil', '-replace', 'A'), ('ditto', '-x', 'a', 'b'), ('gcc', 'a.c')):
            with self.subTest(name=name, args=args):
                self.run_tool(name, *args, ok=False)

    def test_iig_gives_back_the_output_of_the_same_files_only(self):
        source = self.top / 'src/OSObject.iig'
        source.parent.mkdir()
        source.write_text('class OSObject;\n')
        neighbour = source.with_name('IOService.iig')
        neighbour.write_text('class IOService;\n')
        kept = self.top / 'iig' / TOOL.iig_key(source)
        kept.mkdir(parents=True)
        (kept / 'header').write_text('H')
        (kept / 'impl').write_text('I')
        call = ('--def', source, '--header', self.top / 'o.h', '--impl', self.top / 'o.cpp', '--framework-name', 'DriverKit', '--', '-I/x')
        self.run_tool('iig', *call)
        self.assertEqual(((self.top / 'o.h').read_text(), (self.top / 'o.cpp').read_text()), ('H', 'I'))
        neighbour.write_text('class IOService; // changed\n')
        self.assertIn('--pack', self.run_tool('iig', *call, ok=False))

    def test_plutil(self):
        value, source = {'CFBundleName': 'k', 'n': [1, True]}, self.top / 'a.plist'
        source.write_bytes(plistlib.dumps(value))
        self.assertEqual(self.run_tool('plutil', '-extract', 'CFBundleName', 'raw', '-n', source), 'k')
        for form in ('binary1', 'xml1'):
            self.run_tool('plutil', '-convert', form, '-o', self.top / form, source)
            self.assertEqual(plistlib.loads((self.top / form).read_bytes()), value)
        self.assertEqual(json.loads(self.run_tool('plutil', '-convert', 'json', '-o', '-', source)), value)
        source.write_text('<plist><dict>')
        self.run_tool('plutil', '-lint', source, ok=False)

    def test_firehose_with_another_source_stops(self):
        project = self.top / 'libdispatch/libdispatch.xcodeproj'
        project.mkdir(parents=True)
        (project / 'project.pbxproj').write_text(
            '\t\tAAAAAAAAAAAAAAAAAAAAAAAA /* libfirehose_kernel */ = {\n\t\t\tisa = PBXNativeTarget;\n\t\t\tbuildPhases = (\n'
            '\t\t\t\tBBBBBBBBBBBBBBBBBBBBBBBB /* Sources */,\n\t\t\t);\n\t\t\tname = libfirehose_kernel;\n\t\t};\n'
            '\t\tBBBBBBBBBBBBBBBBBBBBBBBB /* Sources */ = {\n\t\t\tfiles = (\n\t\t\t\tC /* firehose_buffer.c in Sources */,\n'
            '\t\t\t\tD /* new.c in Sources */,\n\t\t\t);\n\t\t};\n')
        self.assertIn('new.c', self.run_tool('xcodebuild', 'install', '-project', project, '-target', 'libfirehose_kernel', '-sdk', 'iphoneos', ok=False))

    def test_xnus_makefiles_get_the_sdk_they_ask_for(self):
        """The fragment as XNU's make reads it, twice: the headers' step asks for macosx, the kernel for iphoneos."""
        self.program(self.bin / 'nproc', 'echo 16')
        self.program(self.bin / 'awk', 'echo 34359738368')      # no /proc on a Mac
        fragment = self.top / 'xnu-linux.mk'
        fragment.write_text((HERE / 'xnu-linux.mk').read_text().replace('CROSS := /opt/cross', f'CROSS := {self.top}'))
        makefile = self.top / 'Makefile'
        makefile.write_text(f'include {fragment}\nCC = apple\nall:\n\t@echo $(SDKROOT_RESOLVED) $(SDKVERSION) $(PLATFORM) $(CC) $(DO_CTFMERGE) $(SYSCTL_HW_LOGICALCPU)\n'
                            '\t@[ -z "$(NEXT)" ] || $(MAKE) --no-print-directory SDKROOT=$(NEXT) NEXT=\n')
        out = subprocess.run(['make', '-f', makefile, 'SDKROOT=iphoneos', 'NEXT=macosx', f'MAKE=make -f {makefile}'], capture_output=True, text=True,
                             env={**self.env, 'PATH': f'{self.bin}:{self.env["PATH"]}'}, check=True).stdout.splitlines()
        self.assertEqual(out, [f'{self.top}/sdk/iPhoneOS.sdk 27.3 iPhoneOS {self.bin}/clang 0 16', f'{self.top}/sdk/MacOSX.sdk 27.3.1 MacOSX {self.bin}/clang 0 16'])


class Recipe(unittest.TestCase):
    @unittest.skipUnless(sys.platform == 'darwin', "compares with Apple's clang")
    def test_apples_clang_defines_the_same_architecture(self):
        for flags in ([], ['-march=armv8-a'], ['-march=armv8.1-a'], ['-march=armv8.2-a'], ['-march=armv8.4-a'], ['-march=armv8.5a+crypto'], ['-march=armv8.6-a'],
                      ['-march=armv9-a'], ['-march=armv9.2-a'], ['-march=armv8.5a+crypto', '-march=armv8.1-a']):
            said = subprocess.check_output(['xcrun', '-sdk', 'iphoneos', 'clang', '-target', 'arm64e-apple-ios26.0', '-mkernel', *flags, '-x', 'c', '-E', '-dM', '/dev/null'], text=True)
            self.assertEqual(sorted(f'-D{name}=1' for name in re.findall(r'__ARM_ARCH_8_\d+__', said)), TOOL.architecture_macros(flags), flags)

    def test_another_image_is_another_cache(self):
        """Otherwise the lane would give back the kernel that the replaced compiler made."""
        sys.path[:0] = [str(HERE), str(HERE.parent)]
        lane, image = load('lane', HERE / 'lane.py'), load('image', HERE / 'image.py').image()
        with tempfile.TemporaryDirectory() as tmp:
            Path(tmp, 'ld').write_text('')
            Path(tmp, 'site.toml').write_text(f'repo = "{REPO}"\nwork = "{tmp}/work"\ntrunk = "main"\njobs = 1\n[env]\n[kernel_env]\n')
            with mock.patch.object(lane, 'LINKER', Path(tmp, 'ld')), mock.patch.dict(os.environ, dict.fromkeys(lane.FROM_IMAGE, 'x'), PIANO_PIPELINE_CONFIG=f'{tmp}/site.toml'):
                self.assertEqual(lane.container_site().cache, Path(tmp, 'work/cache', image.split(':')[1]))

    @unittest.skipUnless(sys.platform == 'darwin', "compares with the Mac's headers")
    def test_the_macs_headers_say_the_same(self):
        """include/ holds a few of Darwin's words: each is the one of the SDK."""
        for header in ('net/if_dl.h', 'net/if_types.h', 'net/if_media.h', 'mach/boolean.h', 'sys/sysctl.h'):
            names = re.findall(r'^#define (\w+) ', (HERE / 'include' / header).read_text(), re.M)
            lines = ''.join(f'printf("{name} %d\\n", (int)({name}));' for name in names)
            more = {'net/if_dl.h': 'struct sockaddr_dl d = {.sdl_nlen = 3}; printf("%zu %zu %zu", sizeof d, offsetof(struct sockaddr_dl, sdl_alen), (size_t)(LLADDR(&d) - (char *)&d));',
                    'mach/boolean.h': 'printf("%zu %d", sizeof(boolean_t), (boolean_t)-1 < 0);'}.get(header, '')
            said = []
            with tempfile.TemporaryDirectory() as tmp:
                source = Path(tmp, 'x.c')
                for name, path in (('ours', f'"{HERE}/include/{header}"'), ('theirs', f'<{header}>')):
                    source.write_text(f'#include <stddef.h>\n#include <stdio.h>\n#include <sys/socket.h>\n#undef AF_LINK\n#ifdef THEIRS\n#define AF_LINK 18\n#endif\n#include {path}\n'
                                      f'int main(void) {{ {lines}{more} }}\n')
                    subprocess.run(['cc', *(['-DTHEIRS'] if name == 'theirs' else []), source, '-o', Path(tmp, name)], check=True)
                    said.append(subprocess.check_output([Path(tmp, name)], text=True))
            self.assertEqual(*said, header)

    def test_the_image_has_its_parts_and_its_name_follows_them(self):
        image = load('image', HERE / 'image.py')
        copied = [name for row in re.findall(r'^COPY ([^-].*) /opt/cross/', (HERE / 'Dockerfile').read_text(), re.M) for name in row.split()]
        self.assertEqual({p.split('/')[0] for p in image.PARTS}, {'Dockerfile', *(c.rstrip('/') for c in copied)})
        before = image.image()
        with tempfile.TemporaryDirectory() as tmp:
            for name in image.PARTS:
                path = Path(tmp, name)
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes((HERE / name).read_bytes())
            image.HERE = Path(tmp)
            self.assertEqual(image.image(), before)
            Path(tmp, 'cc_kext.c').write_text('int changed;')
            self.assertNotEqual(image.image(), before)

    def test_every_suite_with_an_apple_framework_runs_on_the_mac(self):
        builders = {p.name: p.read_text() for p in (REPO / 'tooling/k27').glob('build-native-*.sh')}
        listed = re.findall(r'^  (package/\S+)$', (HERE / 'mac-suites.sh').read_text(), re.M)
        on_mac = ''.join((REPO / name).read_text() for name in listed)
        for suite in (REPO / 'package').glob('*/tests/*.sh'):
            if '-framework ' in suite.read_text() and any(f'tests/{suite.name}' in text for text in builders.values()):
                self.assertIn(suite.relative_to(REPO).as_posix(), listed)
                self.assertIn('uname -s', suite.read_text(), f'{suite} would fail on Linux')
        skipping = {p for p in (REPO / 'package').glob('*/tests/*.sh') if 'uname -' in p.read_text()}
        by_builders = {p for p in skipping if any(f'{p.parent.parent.name}/tests/{p.name}' in text or
                       f'$P/tests/{p.name}' in text and f'/{p.parent.parent.name}' in text for text in builders.values())}
        self.assertEqual({p.relative_to(REPO).as_posix() for p in by_builders}, set(listed))   # each that skips a part, and no other
        run_by_builders = ''.join(p.read_text() for p in (REPO / 'package').glob('*/tests/*.sh')
                                  if any(f'tests/{p.name}' in text for text in builders.values()))
        for suite in skipping - by_builders:   # called by another suite
            if suite.name in run_by_builders:
                self.assertIn(suite.name, on_mac)
        for name, text in builders.items():
            for_all = re.sub(r'^if \[\[ \$OSTYPE == darwin\* \]\]; then.*?^fi$', '', text, flags=re.M | re.S)
            self.assertNotIn('-framework ', for_all, f'{name} would fail on Linux')
            for test in re.findall(r'tests/(\w+)\.mm', text):
                self.assertIn(test, on_mac)

    def test_the_gpu_tests_linux_skips_run_on_the_mac(self):
        self.assertIn("PIANO_A830_HOST_TESTS='0'", (HERE / 'lane.py').read_text())
        self.assertRegex((HERE / 'mac-suites.sh').read_text(), r'run-a830-host-tests.py --out "\$logs/a830"; }')

    def test_one_image_definition_serves_x86_and_arm64(self):
        recipe = re.sub(r'^#.*$', '', (HERE / 'Dockerfile').read_text(), flags=re.M)
        lane = (REPO / 'tooling/pipeline/build-linux').read_text()
        volumes = (REPO / 'tooling/linux-build/build_linux.py').read_text()
        for text in (recipe, lane, volumes):
            self.assertNotIn('linux/amd64', text)
        self.assertNotRegex(recipe, r'x86_64|amd64|aarch64-unknown|arm64/')
        self.assertEqual(set(re.findall(r'COPY --from=(\S+)', recipe)), {'toolchain'})       # another image's programs are for one processor
        for used in re.findall(r'\$\(APPLE_TOOLS\)/cctools-dev/(lib/\w+\.a|include)', (HERE / 'xnu-linux.mk').read_text()):
            self.assertRegex(recipe, rf'cp -a [^;]*{Path(used).name}')      # what XNU's own tools are built with
        for machine, refused in (('x86_64', False), ('aarch64', False), ('riscv64', True)):
            with mock.patch('platform.system', return_value='Linux'), mock.patch('platform.machine', return_value=machine):
                lacks = list(load('build_linux', REPO / 'tooling/pipeline/build-linux').lacks())
            self.assertEqual(any(line.startswith('computer:') for line in lacks), refused, machine)

    def test_the_lock_names_digests_only(self):
        rows = json.loads((REPO / 'pins/linux-inputs.lock').read_text())
        self.assertEqual(set(rows), {'sdk.tar', 'iig.tar'})
        for row in rows.values():
            self.assertEqual(set(row), {'size', 'sha256'})
            self.assertRegex(row['sha256'], r'^[0-9a-f]{64}$')

    def test_packing_twice_gives_the_same_bytes(self):
        inputs, digests = load('apple_inputs', HERE / 'apple_inputs.py'), []
        import tarfile
        with tempfile.TemporaryDirectory() as tmp:
            for turn in range(2):
                root = Path(tmp, f'{turn}/usr/include')
                root.mkdir(parents=True)
                (root / 'b.h').write_text('b')
                (root / 'a.h').symlink_to('b.h')
                os.utime(root / 'b.h', (turn, turn))
                with tarfile.open(Path(tmp, f'{turn}.tar'), 'w') as tar:
                    inputs.add_tree(tar, Path(tmp, str(turn)), 'usr/include', 'X.sdk')
                digests.append(hashlib.sha256(Path(tmp, f'{turn}.tar').read_bytes()).hexdigest())
        self.assertEqual(*digests)


if __name__ == '__main__':
    unittest.main()
