#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host tests for check-kext-imports.py: synthetic 64-bit Mach-O files and the collection fixture objects."""
import json
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOL = Path(__file__).with_name('check-kext-imports.py')
FIXTURES = Path(__file__).with_name('kext-imports-fixtures')
MH_MAGIC_64, CPU_TYPE_ARM64 = 0xfeedfacf, 0x0100000c
MH_OBJECT, MH_EXECUTE, MH_FILESET = 1, 2, 12
LC_SYMTAB, LC_FILESET_ENTRY = 2, 0x80000035
N_EXT, N_SECT, N_UNDF = 0x01, 0x0e, 0x00
ENTRY_OFFSET = 0x100


def macho_with_symtab(filetype, rows, base=0):
    """Build a header and LC_SYMTAB; rows are (name, type, section, value)."""
    strings = bytearray(b'\0')
    entries = bytearray()
    for name, n_type, n_sect, n_value in rows:
        strx = len(strings)
        strings += name.encode() + b'\0'
        entries += struct.pack('<IBBHQ', strx, n_type, n_sect, 0, n_value)
    symoff = base + 56
    header = struct.pack('<8I', MH_MAGIC_64, CPU_TYPE_ARM64, 0, filetype,
                         1, 24, 0, 0)
    symtab = struct.pack('<6I', LC_SYMTAB, 24, symoff, len(rows),
                         symoff + len(entries), len(strings))
    return header + symtab + entries + strings


def fileset_kernel(defined):
    # The top-level fileset deliberately has no LC_SYMTAB. The embedded
    # MH_EXECUTE uses absolute file offsets, as real MH_FILESET kernels do.
    embedded = macho_with_symtab(
        MH_EXECUTE, [(name, N_SECT | N_EXT, 1, 0x1000) for name in defined],
        base=ENTRY_OFFSET)
    entry_name = b'com.apple.kernel\0'
    cmdsize = (32 + len(entry_name) + 7) & ~7
    entry = struct.pack('<IIQQII', LC_FILESET_ENTRY, cmdsize, 0x1000,
                        ENTRY_OFFSET, 32, 0) + entry_name
    entry += bytes(cmdsize - len(entry))
    header = struct.pack('<8I', MH_MAGIC_64, CPU_TYPE_ARM64, 0, MH_FILESET,
                         1, len(entry), 0, 0)
    return header + entry + bytes(ENTRY_OFFSET - 32 - len(entry)) + embedded


def plain_kernel(defined):
    return macho_with_symtab(
        MH_EXECUTE, [(name, N_SECT | N_EXT, 1, 0x1000) for name in defined])


def object_file(extra_undefined=()):
    rows = [('_from_fileset', N_UNDF | N_EXT, 0, 0),
            ('_defined_here', N_SECT | N_EXT, 1, 0x2000)]
    rows += [(name, N_UNDF | N_EXT, 0, 0) for name in extra_undefined]
    return macho_with_symtab(MH_OBJECT, rows)


class TestKextImports(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        root = Path(temporary.name)
        self.fileset = root / 'fileset.macho'
        self.plain = root / 'plain.macho'
        self.fileset.write_bytes(fileset_kernel(['_from_fileset']))
        self.plain.write_bytes(plain_kernel(['_from_fileset']))
        object_path = root / 'object.macho'
        object_path.write_bytes(object_file())
        self.resolved_objects = root / 'resolved.json'
        self.resolved_objects.write_text(json.dumps([str(object_path)]))
        missing_path = root / 'missing-object.macho'
        missing_path.write_bytes(object_file(['_truly_missing']))
        self.missing_objects = root / 'missing.json'
        self.missing_objects.write_text(json.dumps([str(missing_path)]))

    def check(self, kernel, objects):
        return subprocess.run(
            [sys.executable, str(TOOL), str(objects), str(kernel)],
            capture_output=True, text=True, check=False)

    def test_fileset_embedded_symbols_resolve(self):
        result = self.check(self.fileset, self.resolved_objects)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout,
                         'check-kext-imports: 1 imports from the kernel, '
                         '0 from the libraries (none), 0 unresolved\n')
        self.assertEqual(result.stderr, '')

    def test_fileset_missing_symbol_still_fails(self):
        result = self.check(self.fileset, self.missing_objects)
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stdout,
                         'check-kext-imports: 1 imports from the kernel, '
                         '0 from the libraries (none), 1 unresolved\n'
                         '  unresolved _truly_missing (in missing-object.macho)\n')
        self.assertEqual(result.stderr, '')

    def test_non_fileset_output_is_byte_identical(self):
        for objects in (self.resolved_objects, self.missing_objects):
            with self.subTest(objects=objects.name):
                plain = self.check(self.plain, objects)
                fileset = self.check(self.fileset, objects)
                self.assertEqual(plain.stdout.encode(), fileset.stdout.encode())
                self.assertEqual(plain.stderr.encode(), fileset.stderr.encode())
                self.assertEqual(plain.returncode, fileset.returncode)

    def test_own_class_registration_is_refused(self):
        # W-569: a kext that calls preModLoad/postModLoad itself takes the two class locks in the wrong order, kernel export or not.
        names = ['__ZN11OSMetaClass10preModLoadEPKc', '__ZN11OSMetaClass11postModLoadEPv']
        with tempfile.TemporaryDirectory() as root:
            root = Path(root)
            (root / 'kernel.macho').write_bytes(plain_kernel(['_from_fileset', *names]))
            (root / 'late.o').write_bytes(object_file(names))
            (root / 'late.json').write_text(json.dumps([str(root / 'late.o')]))
            (root / 'manifest.json').write_text(json.dumps([{'name': 'Late', 'objects': [str(root / 'late.o')]}]))
            one = self.check(root / 'kernel.macho', root / 'late.json')
            self.assertEqual(one.returncode, 1, one.stdout)
            self.assertIn('0 unresolved', one.stdout)
            every = subprocess.run([sys.executable, str(TOOL), '--manifest', str(root / 'manifest.json'),
                                    '--kernel', str(root / 'kernel.macho')], capture_output=True, text=True, check=False)
            self.assertEqual(every.returncode, 1, every.stdout)
            for name in names:
                self.assertIn(f'  refused {name} (in late.o)', one.stdout)
                self.assertIn(f'  Late: refused {name} (in late.o)', every.stdout)

    def compile_fixture(self, root, source):
        clangxx = shutil.which('clang++') or shutil.which('c++')
        if not clangxx:
            self.skipTest('no clang++ to build the fixture objects')
        output = root / (Path(source).stem + '.o')
        built = subprocess.run([clangxx, '-arch', 'arm64e', '-O0', '-c', str(FIXTURES / source),
                                '-o', str(output)], capture_output=True, text=True, check=False)
        self.assertEqual(built.returncode, 0, built.stderr)
        return output

    def check_manifest(self, entries, kernel=None):
        manifest = Path(self.fixture_root.name) / 'manifest.json'
        manifest.write_text(json.dumps(entries))
        command = [sys.executable, str(TOOL), '--manifest', str(manifest)]
        if kernel is not None:
            command += ['--kernel', str(kernel)]
        return subprocess.run(command, capture_output=True, text=True, check=False)

    def test_cross_kext_call_fails(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.fixture_root = temporary
        root = Path(temporary.name)
        a = self.compile_fixture(root, 'fail_consumer.cpp')
        b = self.compile_fixture(root, 'fail_provider.cpp')
        result = self.check_manifest([{'name': 'FakeA', 'objects': [str(a)]},
                                      {'name': 'FakeB', 'objects': [str(b)]}])
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn('unresolved cross-kext imports', result.stdout)
        self.assertIn('FakeA: provider() (__Z8providerv)', result.stdout)
        self.assertIn('imported by: fail_consumer.o', result.stdout)
        self.assertIn('defined in: FakeB (fail_provider.o)', result.stdout)
        self.assertEqual(result.stderr, '')

    def test_inline_shared_header_passes(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.fixture_root = temporary
        root = Path(temporary.name)
        a = self.compile_fixture(root, 'inline_consumer.cpp')
        b = self.compile_fixture(root, 'inline_peer.cpp')
        result = self.check_manifest([{'name': 'FakeA', 'objects': [str(a)]},
                                      {'name': 'FakeB', 'objects': [str(b)]}])
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('0 unresolved cross-kext imports', result.stdout)
        self.assertEqual(result.stderr, '')

    def test_declared_library_allows_cross_kext_call(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.fixture_root = temporary
        root = Path(temporary.name)
        a = self.compile_fixture(root, 'fail_consumer.cpp')
        b = self.compile_fixture(root, 'fail_provider.cpp')
        result = self.check_manifest([{'name': 'FakeA', 'objects': [str(a)], 'libraries': ['FakeB']},
                                      {'name': 'FakeB', 'objects': [str(b)]}])
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('0 unresolved cross-kext imports', result.stdout)

    def test_gated_kext_gets_no_library_exception(self):
        # P1-1: a kext whose build script runs the per-kext gate accepts only kernel symbols and
        # --library-prefix matches, so its declared library must not excuse the call.
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.fixture_root = temporary
        root = Path(temporary.name)
        a = self.compile_fixture(root, 'fail_consumer.cpp')
        b = self.compile_fixture(root, 'fail_provider.cpp')
        result = self.check_manifest([{'name': 'FakeA', 'objects': [str(a)], 'libraries': ['FakeB'], 'gated': True},
                                      {'name': 'FakeB', 'objects': [str(b)]}])
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn('FakeA: provider() (__Z8providerv)', result.stdout)
        self.assertIn('defined in: FakeB (fail_provider.o)', result.stdout)

    def test_weak_kernel_export_default_is_not_a_cross_kext_import(self):
        # P1-2: PianoA830's weak defaults of kernel exports. Without a kernel table the weak owner
        # is dropped; with a kernel that lacks the symbol the weak owner still fails (no false
        # negative for an extern template); with a kernel that defines it, the kernel rule allows.
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.fixture_root = temporary
        root = Path(temporary.name)
        a = self.compile_fixture(root, 'weak_consumer.cpp')
        b = self.compile_fixture(root, 'weak_provider.cpp')
        entries = [{'name': 'FakeA', 'objects': [str(a)]}, {'name': 'FakeB', 'objects': [str(b)]}]
        result = self.check_manifest(entries)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('0 unresolved cross-kext imports', result.stdout)
        other = root / 'kernel-other.macho'
        other.write_bytes(plain_kernel(['_unrelated_kernel_export']))
        result = self.check_manifest(entries, kernel=other)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn('FakeA: _weak_export (_weak_export)', result.stdout)
        self.assertIn('defined in: FakeB (weak_provider.o)', result.stdout)
        kernel = root / 'kernel-weak.macho'
        kernel.write_bytes(plain_kernel(['_weak_export']))
        result = self.check_manifest(entries, kernel=kernel)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == '__main__':
    unittest.main()
