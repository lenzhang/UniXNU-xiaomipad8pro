#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors
# Copyright (c) 2026-2027, Leo Zhang
# Origin: yzddmr6/onepluspad-2pro-macos fb47694a300438899c5e001203c158c0c64b5e85 tests/build/test_kc_hooks.py
"""check-mac-hooks.py on a made-up policy: matching types pass, a changed one is named, a missing input never passes."""
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

TOOL = Path(__file__).resolve().parents[1] / 'check-mac-hooks.py'
tool = runpy.run_path(str(TOOL))

HOOKS = 24
HEADER = ''.join(f'typedef int mpo_h{i}_t(\n\tkauth_cred_t cred, /* a (comment) */\n\tstruct s{i} value\n\t);\n' for i in range(HOOKS)) + (
    'typedef void mpo_reserved_hook_t(void);\nstruct mac_policy_ops {\n' +
    ''.join(f'\tmpo_h{i}_t *mpo_h{i};\n' if i != 5 else '\tmpo_reserved_hook_t *mpo_reserved05;\n' for i in range(HOOKS)) + '\n};\n')
TABLE, CONF = 0x1000, 0x2000


def collection(changed=None):
    """An extension whose policy fills every hook; `changed` is signed with another type."""
    kinds = [tool['discriminator']('FiP' + f'{len(str(i)) + 1}s{i}E') for i in range(HOOKS)]
    if changed is not None:
        kinds[changed] ^= 1
    sites = [(TABLE + 8 * i, 0, 0x9000, True, kind, False, 0) for i, kind in enumerate(kinds)] + [(CONF, 0, TABLE, False, 0, False, 0)]
    return mock.Mock(entries=['com.apple.kernel', 'org.example.policy'], chained_sites=lambda: sites,
                     macho=lambda name: {'segments': [{'name': '__DATA_CONST', 'va': TABLE, 'size': 0x2000}]})


class Hooks(unittest.TestCase):
    def test_matching_types_pass_and_uncalled_hooks_are_listed(self):
        self.assertEqual(tool['check'](collection(), HEADER),
                         (['org.example.policy: 24 security hooks; this kernel never calls 5'], []))

    def test_a_changed_type_is_named(self):
        _, wrong = tool['check'](collection(changed=7), HEADER)
        self.assertEqual(len(wrong), 1)
        self.assertRegex(wrong[0], r'org\.example\.policy: hook 7 mpo_h7 is signed 0x[0-9a-f]{4}')

    def test_encoding(self):
        self.assertEqual([tool['encoded'](kind) for kind in ('void', 'const struct cs_blob *', 'struct vnode', 'vnode_t', 'user_addr_t')],
                         ['v', 'P', '5vnode', 'P', 'i'])

    def test_a_missing_input(self):
        with tempfile.TemporaryDirectory() as work:
            header = Path(work, 'mac_policy.h')
            header.write_text(HEADER)
            for args in ((f'{work}/absent', '--header', header), (header, '--header', f'{work}/absent')):
                done = subprocess.run([sys.executable, '-B', TOOL, *args], capture_output=True, text=True)
                self.assertEqual(done.returncode, 2, done.stdout + done.stderr)


if __name__ == '__main__':
    unittest.main()
