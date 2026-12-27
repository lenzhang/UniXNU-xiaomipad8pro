#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Copy signed and unsigned Blocks with the code of patches/k27/0155 on the host.

macOS kexts sign the descriptor pointer of their Blocks with its address, kexts and kernel code built from this tree do not. The
descriptor read and the copy step are taken from the patch and compiled with software pointer signing: a signature is a tag in
bits 48-63 made from the pointer, the key and the discriminator, and a wrong one ends the process as the CPU does. The lines
before the patch are run on the same Blocks and must fail on the signed one.

  test-block-descriptors.py [--patch FILE]
"""
import argparse
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

PATCH = Path(__file__).resolve().parents[2] / 'patches/k27/0155-k27-macos-block-descriptors-and-desktop-sizing.patch'
FLAGS = ('-std=c++17', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-fno-sanitize-recover=all')

MODEL = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define XNU_TARGET_OS_OSX 1
enum { ptrauth_key_asda = 2 };
#define _Block_descriptor_ptrauth_discriminator 0xC0BB
struct Block_descriptor_1 { uintptr_t reserved, size; };
struct Block_layout { void *isa; int flags, reserved; void (*invoke)(void *, ...); Block_descriptor_1 *descriptor; int captured; };

static const uintptr_t VA = (uintptr_t(1) << 48) - 1;
static uintptr_t tag(uintptr_t p, uintptr_t key, uintptr_t disc)
{
	uintptr_t h = ((p & VA) ^ disc * 0x9e3779b97f4a7c15 ^ key << 7) * 0xbf58476d1ce4e5b9;
	return (h >> 48 | 1) << 48;
}
static uintptr_t ptrauth_blend_discriminator(const void *address, uintptr_t disc)
{ return (uintptr_t(address) & VA) | disc << 48; }
template <typename T> static T ptrauth_strip(T p, int) { return T(uintptr_t(p) & VA); }
template <typename T> static T sign(T p, int key, uintptr_t disc) { return T((uintptr_t(p) & VA) | tag(uintptr_t(p), key, disc)); }
template <typename T> static T ptrauth_auth_data(T p, int key, uintptr_t disc)
{
	if (sign(p, key, disc) != p) {
		printf("authentication failure\n");
		exit(3);
	}
	return ptrauth_strip(p, key);
}
template <typename T> static T ptrauth_auth_and_resign(T p, int key, uintptr_t disc, int key2, uintptr_t disc2)
{ return sign(ptrauth_auth_data(p, key, disc), key2, disc2); }

static inline void *
@get_descriptor@

static Block_layout *
copy(Block_layout *aBlock)
{
	size_t size = static_cast<Block_descriptor_1 *>(_Block_get_descriptor(aBlock))->size;
	Block_layout *result = static_cast<Block_layout *>(malloc(size));
	memmove(result, aBlock, size);
#if 1	/* ptrauth_calls */
@copy_step@
	return result;
}

int
main(int argc, char **argv)
{
	static Block_descriptor_1 descriptor = {0, sizeof(Block_layout)};
	Block_layout block = {nullptr, 0, 0, nullptr, &descriptor, 42};
	bool is_signed = argc > 1 && !strcmp(argv[1], "signed");
	if (argc > 1 && !strcmp(argv[1], "forged")) {
		block.descriptor = sign(&descriptor, ptrauth_key_asda, 1);
	}
	if (is_signed) {
		block.descriptor = sign(&descriptor, ptrauth_key_asda,
		    ptrauth_blend_discriminator(&block.descriptor, _Block_descriptor_ptrauth_discriminator));
	}
	/* the copy of a copy: the second one starts from a signature the first one made */
	Block_layout *first = copy(&block), *second = copy(first);
	bool ok = _Block_get_descriptor(second) == &descriptor && second->captured == 42 &&
	    (second->descriptor != &descriptor) == is_signed && (first->descriptor != second->descriptor) == is_signed;
	free(first);
	free(second);
	printf(ok ? "copied\n" : "wrong copy\n");
	return !ok;
}
'''


def side(patch, path, before):
    """The one hunk of PATH as it was before or is after the patch."""
    lines, take, hunks = [], False, 0
    for line in patch.read_text().splitlines():
        if line.startswith(('diff --git', '--- ')):
            take = False
        elif line.startswith('+++ '):
            take = line == f'+++ b/{path}'
        elif take and line.startswith('@@'):
            hunks += 1
        elif take and line[:1] in (' ', '', '-' if before else '+'):
            lines.append(line[1:])
    if hunks != 1:
        raise AssertionError(f'{path}: {hunks} hunks')
    return '\n'.join(lines)


def build(directory, before):
    get = side(PATCH, 'libkern/libkern/Block_private.h', before)
    get = get[get.index('_Block_get_descriptor('):]
    if '#else' in get and '#endif' not in get.split('#else', 1)[1]:
        get = get.split('#else', 1)[0] + '#else\n\treturn aBlock->descriptor;\n#endif\n}'    # the hunk ends at the #else
    source = MODEL.replace('@get_descriptor@', get).replace('@copy_step@', side(PATCH, 'libkern/libclosure/runtime.cpp', before))
    # the kernel is arm64e code whose own Blocks are unsigned
    source = source.replace('__has_feature(ptrauth_signed_block_descriptors)', '0').replace('__has_feature(ptrauth_calls)', '1')
    path = Path(directory) / ('before' if before else 'after')
    path.with_suffix('.cpp').write_text(source)
    subprocess.run([os.environ.get('CXX', 'c++'), *FLAGS, '-o', path, path.with_suffix('.cpp')], check=True)
    return path


class BlockDescriptors(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.scratch = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.scratch.cleanup)
        cls.after = build(cls.scratch.name, False)

    def run_block(self, binary, kind):
        got = subprocess.run([binary, kind], capture_output=True, text=True)
        return got.returncode, got.stdout.strip()

    def test_signed_unsigned_and_forged(self):
        self.assertEqual(self.run_block(self.after, 'signed'), (0, 'copied'))
        self.assertEqual(self.run_block(self.after, 'unsigned'), (0, 'copied'))
        self.assertEqual(self.run_block(self.after, 'forged'), (3, 'authentication failure'))

    def test_the_lines_before_the_patch_cannot_read_a_signed_descriptor(self):
        before = build(self.scratch.name, True)
        self.assertEqual(self.run_block(before, 'unsigned'), (0, 'copied'))
        self.assertNotEqual(self.run_block(before, 'signed')[0], 0)


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--patch', type=Path)
    a, rest = p.parse_known_args()
    PATCH = (a.patch or PATCH).resolve()
    unittest.main(argv=[sys.argv[0], *rest])
