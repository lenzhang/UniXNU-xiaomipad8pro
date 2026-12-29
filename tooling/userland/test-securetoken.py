#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Host tests of piano-securetoken.sh with stand-ins for dscl, ioreg and logger, and of its unit and task: two made-up accounts whose
records are files of a temporary directory. Nothing of this computer's accounts is read.
"""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import tomllib
import unittest

HERE = Path(__file__).resolve().parent
SCRIPT = HERE / 'piano-securetoken.sh'
MARK = ';DisabledTags;SecureToken'
SHADOW = ';ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2,SRP-RFC5054-4096-SHA512-PBKDF2>'
KERBEROS = ';Kerberosv5;;alice@LKDC:SHA1.00;LKDC:SHA1.00;'
DSCL = r'''#!/usr/bin/env python3
"""One value per line in $ACCOUNTS/<name>/AuthenticationAuthority; the uid in $ACCOUNTS/<name>/uid."""
import os, pathlib, sys
accounts = pathlib.Path(os.environ['ACCOUNTS'])
with open(accounts / 'calls', 'a') as calls:
    calls.write(' '.join(sys.argv[1:]) + '\n')
node, verb, path, key, *values = sys.argv[1:]
assert node == '.'
if verb == '-search':
    for account in sorted(accounts.iterdir()):
        if account.is_dir() and (account / 'uid').read_text() == values[0]:
            print(f'{account.name}\t\tUniqueID = (\n    "{values[0]}"\n)')
    sys.exit()
record = accounts / pathlib.Path(path).name / key
lines = record.read_text().splitlines() if record.exists() else []
if verb == '-read':
    print(f'{key}: ' + ' '.join(lines) if lines else f'No such key: {key}')
elif verb == '-delete':
    assert len(values) == 1, 'without a value dscl deletes the whole attribute'
    if os.environ.get('DSCL_FAILS'):
        sys.exit(40)
    record.write_text(''.join(line + '\n' for line in lines if line != values[0]))
else:
    sys.exit(f'unexpected {verb}')
'''


class SecureTokenTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix='test-securetoken-')
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.accounts = self.root / 'accounts'
        self.program('dscl', DSCL)
        self.program('logger', '#!/bin/sh\nexit 0\n')
        self.kernel(True)
        self.account('alice', 501, [SHADOW, KERBEROS, MARK])
        self.account('bob', 502, [SHADOW, MARK])

    def program(self, name, text):
        path = self.root / 'bin' / name
        path.parent.mkdir(exist_ok=True)
        path.write_text(text)
        path.chmod(0o755)

    def kernel(self, tokens):
        line = '      "SoftwareSecureToken" = Yes\n' if tokens else ''
        self.program('ioreg', '#!/bin/sh\n[ "$*" = "-rd1 -c AppleKeyStore" ] || exit 1\ncat << "E"\n+-o AppleKeyStore  <class AppleKeyStore>\n    {\n'
                              f'      "NativeKeyStoreEvents" = Yes\n{line}    }}\nE\n')

    def account(self, name, uid, values):
        directory = self.accounts / name
        directory.mkdir(parents=True, exist_ok=True)
        (directory / 'uid').write_text(str(uid))
        (directory / 'AuthenticationAuthority').write_text(''.join(value + '\n' for value in values))

    def values(self, name):
        return (self.accounts / name / 'AuthenticationAuthority').read_text().splitlines()

    def run_script(self, **extra):
        (self.accounts / 'calls').write_text('')
        ran = subprocess.run(['/bin/sh', str(SCRIPT)], capture_output=True, text=True,
                             env={'PATH': f'{self.root / "bin"}:/usr/bin:/bin', 'ACCOUNTS': str(self.accounts), **extra})
        changed = [call for call in (self.accounts / 'calls').read_text().splitlines() if ' -delete ' in f' {call} ']
        return ran.returncode, ran.stdout, changed

    def test_only_the_mark_of_the_first_account_goes(self):
        code, out, changed = self.run_script()
        self.assertEqual((code, len(changed)), (0, 1), out)
        self.assertEqual(self.values('alice'), [SHADOW, KERBEROS])
        self.assertEqual(self.values('bob'), [SHADOW, MARK])
        code, out, changed = self.run_script()   # the next boot
        self.assertEqual((code, changed), (0, []), out)

    def test_a_kernel_without_tokens_changes_nothing(self):
        self.kernel(False)
        code, out, changed = self.run_script()
        self.assertEqual((code, changed, self.values('alice')), (0, [], [SHADOW, KERBEROS, MARK]), out)

    def test_an_account_with_a_token_or_none_at_all(self):
        self.account('alice', 501, [SHADOW, ';SecureToken;'])
        code, out, changed = self.run_script()
        self.assertEqual((code, changed, self.values('alice')), (0, [], [SHADOW, ';SecureToken;']), out)
        self.account('alice', 503, [SHADOW, MARK])   # before Setup Assistant made one
        code, out, changed = self.run_script()
        self.assertEqual((code, changed, self.values('alice')), (0, [], [SHADOW, MARK]), out)

    def test_a_failure_is_reported_and_the_next_boot_completes_it(self):
        code, out, _ = self.run_script(DSCL_FAILS='1')
        self.assertEqual((code, self.values('alice')), (1, [SHADOW, KERBEROS, MARK]), out)
        self.assertEqual((self.run_script()[0], self.values('alice')), (0, [SHADOW, KERBEROS]))

    def test_unit_and_task(self):
        units = {unit['name']: unit for unit in tomllib.loads((HERE.parents[1] / 'configs/userland.toml').read_text())['unit']}
        self.assertTrue(units['piano-securetoken']['default_on'])
        self.assertEqual(units['piano-securetoken']['file'], [{'source': 'tooling/userland/piano-securetoken.sh', 'build': 'copy',
                                                               'dest': '/usr/local/libexec/piano-securetoken', 'mode': '0755'}])
        row = re.search(r'\{ \.scope = SYSTEM, \.label = "com\.unixnu\.piano-securetoken",(.*?) \},\n', (HERE / 'startup-jobs/tasks.h').read_text(), re.S)
        self.assertIn('{"/usr/local/libexec/piano-securetoken", NULL}', row[1])
        self.assertIn('AT_LOAD | ONLY_ONCE', row[1])
        self.assertTrue(os.access(SCRIPT, os.X_OK))


if __name__ == '__main__':
    unittest.main(argv=[sys.argv[0], *sys.argv[1:]])
