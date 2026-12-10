#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Universal memory-plan ADT round-trip, malformed-input and old/new-FD static compatibility tests."""
import importlib.util
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOLS = Path(__file__).resolve().parent
DEVICE = TOOLS.parents[1]
sys.path.insert(0, str(TOOLS))
import adt_memory_plan as x


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def prop(name, data):
    b = name.encode().ljust(32, b'\0') + struct.pack('<I', len(data)) + data
    return b + b'\0' * ((-len(b)) % 4)


def node(props, children=()):
    return struct.pack('<II', len(props), len(children)) + b''.join(props) + b''.join(children)


def old_tree():
    chosen = node([prop('name', b'chosen\0'), prop('darwinboot-memory-size', struct.pack('<Q', 0x33fc00000)),
                   prop('dram-base', struct.pack('<Q', 0x8c0000000)), prop('dram-size', struct.pack('<Q', 0x340000000))],
                  [node([prop('name', b'memory-map\0'), prop('RAMDisk', bytes(16))])])
    return node([prop('name', b'device-tree\0')],
                [node([prop('name', b'cpus\0')]), chosen,
                 node([prop('name', b'pram\0'), prop('reg', struct.pack('<QQ', 0xbffe00000, 0x100000))])])


class RoundTrip(unittest.TestCase):
    def test_insert_parse_and_refusals(self):
        tree = old_tree()
        out = x.add_memory_plan_placeholders(tree)
        self.assertTrue(x.has_memory_plan(out))
        self.assertFalse(x.has_memory_plan(tree))
        self.assertEqual(len(out), len(tree) + sum(36 + size for _, size in x.PLACEHOLDERS))
        values = x.memory_plan_properties(out)
        for name, size in x.PLACEHOLDERS:
            self.assertEqual(values[name], bytes(size))
        parsed, end = load('adt_dump', TOOLS / 'adt-dump.py').parse(out)
        self.assertEqual(end, len(out))
        chosen = next(props for props, _ in parsed[1] if dict(props).get('name') == b'chosen\0')
        self.assertEqual(struct.unpack('<Q', dict(chosen)['darwinboot-memory-size'])[0], 0x33fc00000)
        self.assertEqual(x.ensure_memory_plan_placeholders(out), out)
        self.assertEqual(x.ensure_memory_plan_placeholders(tree), out)
        with self.assertRaisesRegex(ValueError, 'already'):
            x.add_memory_plan_placeholders(out)
        bad = bytearray(out)
        at = bad.index(b'darwinboot-memory-outside\0') + 36
        bad[at] = 1
        with self.assertRaisesRegex(ValueError, 'zeroed placeholder'):
            x.ensure_memory_plan_placeholders(bad)
        # /chosen/piano-inherited-dma: the Final inherited-DMA count, one zeroed u32 the hand-off fills after ExitBootServices.
        self.assertEqual(values['piano-inherited-dma'], bytes(4))
        self.assertIn('piano-inherited-dma', x.NAMES)
        bad = bytearray(out)
        bad[bad.index(b'piano-inherited-dma\0') + 36] = 1
        with self.assertRaisesRegex(ValueError, 'zeroed placeholder'):
            x.ensure_memory_plan_placeholders(bad)
        # the five-property set of an earlier build is incomplete now, never silently completed
        five = bytearray(out)
        at = five.index(b'piano-inherited-dma\0')
        del five[at:at + 36 + 4]
        off, _ = x.find_chosen(out)
        struct.pack_into('<I', five, off, struct.unpack_from('<I', five, off)[0] - 1)
        self.assertFalse(x.has_memory_plan(bytes(five)))
        with self.assertRaisesRegex(ValueError, 'incomplete'):
            x.ensure_memory_plan_placeholders(bytes(five))

    def test_malformed_inputs(self):
        tree = old_tree()
        with self.assertRaises(ValueError):
            x.memory_plan_properties(tree + b'\0')
        with self.assertRaises(ValueError):
            x.memory_plan_properties(tree[:-1])
        outside = node([prop('name', b'device-tree\0')],
                       [node([prop('name', b'chosen\0')]), node([prop('name', b'cpus\0'),
                                                                  prop('piano-memory-plan', bytes(80))])])
        with self.assertRaisesRegex(ValueError, 'outside /chosen'):
            x.memory_plan_properties(outside)
        duplicate = node([prop('name', b'device-tree\0')],
                         [node([prop('name', b'chosen\0'), prop('piano-memory-plan', bytes(80)),
                                prop('piano-memory-plan', bytes(80))])])
        with self.assertRaisesRegex(ValueError, 'duplicate'):
            x.memory_plan_properties(duplicate)
        partial = bytearray(tree)
        payload = prop('piano-memory-plan', bytes(80))
        # A partial set is not silently accepted as universal.
        off, end = x.find_chosen(partial)
        partial[end:end] = payload
        struct.pack_into('<I', partial, off, struct.unpack_from('<I', partial, off)[0] + 1)
        with self.assertRaisesRegex(ValueError, 'incomplete'):
            x.ensure_memory_plan_placeholders(partial)


class OptionalWhy(unittest.TestCase):
    def test_inherited_dma_why_is_optional(self):
        """/chosen/piano-inherited-dma-why (32 zeroed bytes, DarwinBoot 0006's diagnostic record): never part of the six-name
        set, added only on request to a complete set, and its presence changes no answer of the set's readers."""
        six = x.add_memory_plan_placeholders(old_tree())
        self.assertIn(('piano-inherited-dma-why', 32), x.OPTIONAL_PLACEHOLDERS)
        self.assertNotIn('piano-inherited-dma-why', x.NAMES)
        self.assertNotIn('darwinboot-memory-held', x.NAMES)
        self.assertEqual(len(x.NAMES), 6)
        self.assertEqual(x.optional_properties(six), {})
        seven = x.add_optional_placeholders(six, ['piano-inherited-dma-why'])
        self.assertEqual(len(seven), len(six) + 36 + 32)
        self.assertEqual(x.optional_properties(seven), {'piano-inherited-dma-why': bytes(32)})
        self.assertEqual(x.add_optional_placeholders(six, ['piano-inherited-dma-why']), seven)
        self.assertTrue(x.has_memory_plan(seven))
        self.assertEqual(x.memory_plan_properties(seven), x.memory_plan_properties(six))
        self.assertEqual(x.ensure_memory_plan_placeholders(seven), seven)
        off, _ = x.find_chosen(seven)
        self.assertEqual(struct.unpack_from('<I', seven, off)[0], struct.unpack_from('<I', six, off)[0] + 1)
        with self.assertRaisesRegex(ValueError, 'already has the optional'):
            x.add_optional_placeholders(seven)
        with self.assertRaisesRegex(ValueError, 'already'):
            x.add_memory_plan_placeholders(seven)
        with self.assertRaisesRegex(ValueError, 'not an optional'):
            x.add_optional_placeholders(six, ['piano-inherited-dma'])
        with self.assertRaisesRegex(ValueError, 'no memory-plan placeholder set|incomplete'):
            x.add_optional_placeholders(old_tree())
        dirty = bytearray(seven)
        dirty[dirty.index(b'piano-inherited-dma-why\0') + 36] = 0x57
        with self.assertRaisesRegex(ValueError, 'piano-inherited-dma-why must be a 32-byte zeroed placeholder'):
            x.ensure_memory_plan_placeholders(bytes(dirty))
        with self.assertRaisesRegex(ValueError, 'duplicate piano-inherited-dma-why'):
            x.optional_properties(bytes(self.twice(seven)))
        # the ADT dumper and the old-FD readers see one more ordinary property
        parsed, end = load('adt_dump', TOOLS / 'adt-dump.py').parse(seven)
        self.assertEqual(end, len(seven))

    @staticmethod
    def twice(tree):
        t = bytearray(tree)
        off, props_end = x.find_chosen(t)
        t[props_end:props_end] = prop('piano-inherited-dma-why', bytes(32))
        struct.pack_into('<I', t, off, struct.unpack_from('<I', t, off)[0] + 1)
        return t

    def test_the_held_list_placeholder_is_optional(self):
        """/chosen/darwinboot-memory-held (DarwinBoot 0006's held list: 32 records of base / size / the EFI type byte, 544
        zeroed bytes): the second optional placeholder, the record's rules exactly. Never part of the six-name set; added on
        request or with all the optional ones, after the record; a hand-written byte in it is not a universal ADT."""
        six = x.add_memory_plan_placeholders(old_tree())
        self.assertIn(('darwinboot-memory-held', 32 * 17), x.OPTIONAL_PLACEHOLDERS)
        held = x.add_optional_placeholders(six, ['darwinboot-memory-held'])
        self.assertEqual(len(held), len(six) + 36 + 544)
        self.assertEqual(x.optional_properties(held), {'darwinboot-memory-held': bytes(544)})
        both = x.add_optional_placeholders(six, ['piano-inherited-dma-why', 'darwinboot-memory-held'])
        self.assertEqual(len(both), len(six) + 2 * 36 + 32 + 544)
        self.assertEqual(x.optional_properties(both), {'piano-inherited-dma-why': bytes(32), 'darwinboot-memory-held': bytes(544)})
        self.assertEqual(x.add_optional_placeholders(x.add_optional_placeholders(six, ['piano-inherited-dma-why']),
                                                    ['darwinboot-memory-held']), both)
        # one more property of /chosen, in the record's order; the six names and the old-FD readers see nothing new
        off, _ = x.find_chosen(both)
        six_off, _ = x.find_chosen(six)
        self.assertEqual(struct.unpack_from('<I', both, off)[0], struct.unpack_from('<I', six, six_off)[0] + 2)
        self.assertEqual(both.index(b'piano-inherited-dma-why\0') < both.index(b'darwinboot-memory-held\0'), True)
        self.assertTrue(x.has_memory_plan(both) and x.has_memory_plan(held))
        self.assertEqual(x.memory_plan_properties(both), x.memory_plan_properties(six))
        self.assertEqual(x.memory_plan_properties(held), x.memory_plan_properties(six))
        self.assertEqual(x.ensure_memory_plan_placeholders(both), both)
        self.assertEqual(x.ensure_memory_plan_placeholders(held), held)
        parsed, end = load('adt_dump', TOOLS / 'adt-dump.py').parse(both)
        self.assertEqual(end, len(both))
        for odd in (['darwinboot-memory-held-list'], ['darwinboot-memory-held', 'piano-memory-plan']):
            with self.assertRaisesRegex(ValueError, 'not an optional placeholder'):
                x.add_optional_placeholders(six, odd)
        dirty = bytearray(held)
        dirty[dirty.index(b'darwinboot-memory-held\0') + 36 + 17 * 3] = 0x57
        with self.assertRaisesRegex(ValueError, 'darwinboot-memory-held must be a 544-byte zeroed placeholder'):
            x.ensure_memory_plan_placeholders(bytes(dirty))

    def test_fastrpc_dma_is_an_image_opt_in(self):
        six = x.add_memory_plan_placeholders(old_tree())
        self.assertNotIn('piano-fastrpc-dma', x.NAMES)
        self.assertNotIn('piano-fastrpc-dma', x.optional_properties(six))
        arena = x.add_optional_placeholders(six, ['piano-fastrpc-dma'])
        self.assertEqual(x.optional_properties(arena), {'piano-fastrpc-dma': bytes(16)})
        self.assertEqual(x.memory_plan_properties(arena), x.memory_plan_properties(six))
        self.assertEqual(x.ensure_memory_plan_placeholders(arena), arena)


class GeneratedAdt(unittest.TestCase):
    def test_default_adt_is_universal_with_the_old_fd_fallback(self):
        """The default ADT carries the placeholders and the one static geometry an FD before 0006 serves on every capacity
        (ram_profiles.OldFdFallback: review P1-4; the 16g values of before drew NO WINDOW on an 8 GB unit with an old FD)."""
        research = Path(os.environ.get('UNIXNU_RESEARCH', Path.home() / 'Downloads/XiaomiPad8Pro-Ubuntu/unixnu-research'))
        if not (shutil.which('dtc') and (research / 'UniXNU/scripts/unixnu/config.py').exists()
                and (research / 'UniXNU-sm8750-common/dts').exists()):
            self.skipTest(f'no dtc or research tree at {research}')
        with tempfile.TemporaryDirectory(prefix='adt-memory-plan-') as tmp:
            out = Path(tmp) / 'piano.adt'
            env = {**os.environ, 'UNIXNU_RESEARCH': str(research)}
            result = subprocess.run([sys.executable, str(TOOLS / 'make-piano-adt.py'), str(out),
                                     '--unique-chip-id', '47554e5941480001', '--data', '--trust'],
                                    capture_output=True, text=True, env=env, cwd=DEVICE)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            tree = out.read_bytes()
            self.assertTrue(x.has_memory_plan(tree))
            parsed = load('adt_dump', TOOLS / 'adt-dump.py').parse_tree(tree)
            chosen = next(dict(props) for props, _ in parsed[1] if dict(props).get('name') == b'chosen\0')
            # New ESP + old FD: the smallest class's run, the request one block below its row's, /pram 2 MiB below its top.
            self.assertEqual(struct.unpack('<Q', chosen['darwinboot-memory-size'])[0], 0x13fa00000)
            self.assertEqual(struct.unpack('<QQ', chosen['dram-base'] + chosen['dram-size']),
                             (0x8c0000000, 0x140000000))
            pram = next(dict(props) for props, _ in parsed[1] if dict(props).get('name') == b'pram\0')
            self.assertEqual(struct.unpack('<QQ', pram['reg']), (0x9ffe00000, 0x100000))


if __name__ == '__main__':
    unittest.main(verbosity=2)
