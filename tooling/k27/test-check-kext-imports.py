#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host tests for check-kext-imports.py with synthetic 64-bit Mach-O files."""
import json
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOL = Path(__file__).with_name('check-kext-imports.py')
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


if __name__ == '__main__':
    unittest.main()
