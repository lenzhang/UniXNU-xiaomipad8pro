# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The object written without a compiler against clang's of the same images: symbols, their contents, and that ld links it."""
import hashlib
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'support'))
import data_object  # noqa: E402

TARGET = 'arm64e-apple-ios26.0'


def read(path):
    """{symbol: address}, the __const section and its alignment."""
    data = path.read_bytes()
    count, at, symbols, section = struct.unpack_from('<I', data, 16)[0], 32, {}, None
    for _ in range(count):
        kind, size = struct.unpack_from('<II', data, at)
        if kind == data_object.SEGMENT:
            for i in range(struct.unpack_from('<I', data, at + 64)[0]):
                name, segment, address, length, offset, align = struct.unpack_from('<16s16sQQII', data, at + 72 + 80 * i)
                if (name.rstrip(b'\0'), segment.rstrip(b'\0')) == (b'__const', b'__DATA'):
                    section = data[offset:offset + length], align, address
        elif kind == data_object.SYMTAB:
            symoff, n, stroff, _ = struct.unpack_from('<4I', data, at + 8)
            for i in range(n):
                name, flags, _, _, value = struct.unpack_from('<IBBHQ', data, symoff + 16 * i)
                if flags == data_object.N_SECT_EXT:
                    symbols[data[stroff + name:data.index(b'\0', stroff + name)].decode()] = value
        at += size
    return symbols, section


@unittest.skipUnless(shutil.which('clang') and sys.platform == 'darwin', 'compares with the compiler of macOS')
class DataObject(unittest.TestCase):
    def test_it_is_what_the_assembler_makes(self):
        rows = [(dict(symbol='gmu', align=12), b'G' * 5001), (dict(symbol='touch', digest=True), b'T' * 77), (dict(symbol='sqe', align=12), b'S')]
        rows = [(row, data, hashlib.sha256(data).hexdigest()) for row, data in rows]
        with tempfile.TemporaryDirectory() as folder:
            folder = Path(folder)
            lines = ['.section __DATA,__const']
            for i, (row, data, digest) in enumerate(rows):
                (folder / f'{i}.bin').write_bytes(data)
                name = '_' + row['symbol']
                lines += [f'.p2align {row.get("align", 3)}', f'.globl {name}', f'{name}:', f'.incbin "{folder}/{i}.bin"', '.p2align 3',
                          f'.globl {name}_size', f'{name}_size:', f'.quad {len(data)}']
                if row.get('digest'):
                    lines += [f'.globl {name}_sha', f'{name}_sha:', f'.asciz "{digest}"']
            (folder / 'want.S').write_text('\n'.join(lines) + '\n')
            subprocess.run(['clang', '-target', TARGET, '-c', folder / 'want.S', '-o', folder / 'want.o'], check=True)
            data_object.write(folder / 'have.o', data_object.images(rows))
            want, have = read(folder / 'want.o'), read(folder / 'have.o')
            self.assertEqual(have, want)
            self.assertEqual(len(have[0]), 7)
            self.assertEqual((folder / 'have.o').read_bytes()[:16], (folder / 'want.o').read_bytes()[:16])
            subprocess.run(['ld', '-r', '-arch', 'arm64e', folder / 'have.o', '-o', folder / 'linked.o'], check=True)


if __name__ == '__main__':
    unittest.main()
