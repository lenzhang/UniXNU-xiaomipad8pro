#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Host tests for check-kit-trunk-userland.py: a staged kit against the integrated tip's userland units.

The shape under test is the one that kept two finished fixes off the tablet (Step 3.6.74 and 3.6.75): the kit was
staged in a freeze tree whose own freshness gate said "fresh", while the trunk had a newer piano-boot-quiet and a
new default-on unit (piano-iconcache-sync)."""
import hashlib
import json
import os
import plistlib
import subprocess
import sys
import tempfile
from pathlib import Path

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

CHECK = Path(__file__).resolve().parent / 'check-kit-trunk-userland.py'
GIT = ['git', '-c', 'user.name=test', '-c', 'user.email=test@example.invalid', '-c', 'commit.gpgsign=false']

TOML_OLD = '''
[[unit]]
name = "piano-boot-quiet"
default_on = true
[[unit.file]]
source = "tooling/userland/piano-boot-quiet.sh"
build = "copy"
dest = "/usr/local/libexec/piano-boot-quiet.sh"
[[unit.file]]
source = "tooling/userland/com.unixnu.piano-boot-quiet.plist"
build = "copy"
dest = "/Library/LaunchDaemons/com.unixnu.piano-boot-quiet.plist"

[[unit]]
name = "piano-tool"
default_on = true
[[unit.file]]
source = "tooling/native/tool.c"
build = "cc"
inputs = ["package/include/Tool.h"]
dest = "/usr/local/bin/piano-tool"
'''
TOML_NEW = TOML_OLD + '''
[[unit]]
name = "piano-iconcache-sync"
default_on = true
[[unit.file]]
source = "tooling/userland/piano-iconcache-sync.sh"
build = "copy"
dest = "/usr/local/libexec/piano-iconcache-sync"

[[unit]]
name = "piano-optional"
default_on = false
[[unit.file]]
source = "tooling/userland/optional.sh"
build = "copy"
dest = "/usr/local/libexec/piano-optional"

[[unit]]
name = "piano-later"
status = "planned"
default_on = true
'''
JOB = (b'<?xml version="1.0" encoding="UTF-8"?>\n<plist version="1.0">\n<dict>\n'
       b'  <key>Label</key><string>com.unixnu.piano-boot-quiet</string>\n'
       b'  <key>ProgramArguments</key>\n  <array>\n    <string>/bin/sh</string>\n'
       b'    <string>/usr/local/libexec/piano-boot-quiet.sh</string>\n    <string>--boot</string>\n  </array>\n'
       b'  <key>RunAtLoad</key><true/>\n</dict>\n</plist>\n')


def sha(data):
    return hashlib.sha256(data).hexdigest()


class Tree:
    def __init__(self, root):
        self.repo = root / 'repo'
        self.repo.mkdir()
        subprocess.run([*GIT, '-C', self.repo, 'init', '-q'], env=GIT_ENV, check=True)

    def commit(self, files, message):
        for name, data in files.items():
            path = self.repo / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data if isinstance(data, bytes) else data.encode())
        subprocess.run([*GIT, '-C', self.repo, 'add', '-A'], env=GIT_ENV, check=True)
        subprocess.run([*GIT, '-C', self.repo, 'commit', '-q', '-m', message], env=GIT_ENV, check=True)
        return subprocess.check_output([*GIT, '-C', self.repo, 'rev-parse', 'HEAD'], env=GIT_ENV, text=True).strip()


def make_kit(folder, rows, source_head=None):
    """A kit folder: ul-x/live/staging/manifest.tsv + files/, rows = [(unit, dest, staged name, bytes)]."""
    staging = folder / 'ul-x/live/staging'
    (staging / 'files').mkdir(parents=True, exist_ok=True)
    lines = ['# unit\tkind\ton\tmode\towner\tgroup\tsha256\tstaged\tdest\tlabel']
    for unit, dest, name, data in rows:
        staged = f'files/{unit}/{name}'
        (staging / staged).parent.mkdir(parents=True, exist_ok=True)
        (staging / staged).write_bytes(data)
        lines.append('\t'.join([unit, 'file', '1', '0755', 'root', 'wheel', sha(data), staged, dest, '-']))
    (staging / 'manifest.tsv').write_text('\n'.join(lines) + '\n')
    if source_head:
        (folder / 'manifest.json').write_text(json.dumps({'source_head': source_head}))
    return folder


def run(tree, kit, tip, *extra):
    return subprocess.run([sys.executable, str(CHECK), str(kit), '--tip', tip, '--repo', str(tree.repo), *extra],
                          env=GIT_ENV, capture_output=True, text=True, timeout=120)


def main():
    with tempfile.TemporaryDirectory(prefix='test-kit-trunk-') as td:
        root = Path(td)
        tree = Tree(root)
        old_script = b'#!/bin/sh\n# lists com.apple.duetexpertd\n'
        new_script = b'#!/bin/sh\n# com.apple.duetexpertd restored (R2)\n'
        freeze = tree.commit({'configs/userland.toml': TOML_OLD,
                              'tooling/userland/piano-boot-quiet.sh': old_script,
                              'tooling/userland/com.unixnu.piano-boot-quiet.plist': JOB,
                              'tooling/native/tool.c': 'int main(void) { return 0; }\n',
                              'package/include/Tool.h': '#define TOOL 1\n'}, 'freeze')
        # The job as the stager writes it: plistlib bytes, the script named directly (stage.py name_script).
        staged_job = plistlib.dumps({'Label': 'com.unixnu.piano-boot-quiet',
                                     'ProgramArguments': ['/usr/local/libexec/piano-boot-quiet.sh', '--boot'],
                                     'RunAtLoad': True})
        assert staged_job != JOB
        rows = [('piano-boot-quiet', '/usr/local/libexec/piano-boot-quiet.sh', 'piano-boot-quiet.sh', old_script),
                ('piano-boot-quiet', '/Library/LaunchDaemons/com.unixnu.piano-boot-quiet.plist',
                 'com.unixnu.piano-boot-quiet.plist', staged_job),
                ('piano-tool', '/usr/local/bin/piano-tool', 'piano-tool', b'\xcf\xfa\xed\xfe built'),
                ('carried-addon', '/usr/local/libexec/addon', 'addon', b'no recipe in the manifest')]
        kit = make_kit(root / 'kit', rows, source_head=freeze)

        # 1. The kit against the commit it was staged from: PASS, and the re-serialized job is not a finding.
        r = run(tree, kit, freeze)
        assert r.returncode == 0 and r.stdout.startswith('PASS kit userland'), r.stdout + r.stderr
        assert 'STALE' not in r.stdout and '3 unit(s) in the kit' in r.stdout, r.stdout

        # 2. The Step 3.6.74/75 shape: the trunk changes the script and adds a default-on unit; the kit, staged in
        #    the freeze tree, still holds the old copy and has no row for the new unit. Red.
        tip = tree.commit({'configs/userland.toml': TOML_NEW,
                           'tooling/userland/piano-boot-quiet.sh': new_script,
                           'tooling/userland/piano-iconcache-sync.sh': '#!/bin/sh\n',
                           'tooling/userland/optional.sh': '#!/bin/sh\n'}, 'trunk')
        r = run(tree, kit, tip)
        assert r.returncode == 1, r.stdout + r.stderr
        out = r.stdout.splitlines()
        stale = [line for line in out if line.startswith('STALE piano-boot-quiet:')]
        assert len(stale) == 1 and '/usr/local/libexec/piano-boot-quiet.sh' in stale[0], r.stdout
        assert sha(old_script)[:12] in stale[0] and sha(new_script)[:12] in stale[0], stale[0]
        assert f'the kit holds the copy of {freeze[:7]}' in stale[0], stale[0]      # names the commit it carries
        assert 'MISSING piano-iconcache-sync: a default-on unit of the tip with no row in the kit' in out, r.stdout
        assert not any('piano-optional' in line or 'piano-later' in line for line in out), r.stdout
        assert out[-1].startswith('FAIL kit userland') and '2 failing finding(s)' in out[-1], out[-1]

        # 3. The kit staged from the tip (new script, the new unit's row): PASS.
        fresh_rows = [(u, d, n, new_script if n == 'piano-boot-quiet.sh' else data) for u, d, n, data in rows]
        fresh_rows.append(('piano-iconcache-sync', '/usr/local/libexec/piano-iconcache-sync', 'piano-iconcache-sync',
                           b'#!/bin/sh\n'))
        r = run(tree, make_kit(root / 'kit-fresh', fresh_rows, source_head=tip), tip)
        assert r.returncode == 0 and 'PASS' in r.stdout and 'STALE' not in r.stdout and 'MISSING' not in r.stdout, r.stdout

        # 4. A waiver is explicit and printed; one without a reason is a usage error; an unused one is noted.
        r = run(tree, kit, tip, '--accept', 'piano-boot-quiet=owner holds this unit for the next release',
                '--accept', 'piano-iconcache-sync=ships with the next kernel collection')
        assert r.returncode == 0 and r.stdout.count('[accepted: ') == 2 and 'PASS' in r.stdout.splitlines()[-1], r.stdout
        r = run(tree, kit, tip, '--accept', 'piano-boot-quiet=x')
        assert r.returncode == 1 and 'MISSING piano-iconcache-sync' in r.stdout, r.stdout
        assert run(tree, kit, tip, '--accept', 'piano-boot-quiet').returncode == 2
        assert run(tree, kit, tip, '--accept', 'piano-boot-quiet= ').returncode == 2
        r = run(tree, kit, freeze, '--accept', 'piano-tool=nothing to waive')
        assert r.returncode == 0 and 'NOTE --accept piano-tool: no finding for this unit' in r.stdout, r.stdout

        # 5. A launchd job that really differs is stale (content, not bytes); a copy row the kit lacks is ABSENT.
        other_job = plistlib.dumps({'Label': 'com.unixnu.piano-boot-quiet',
                                    'ProgramArguments': ['/usr/local/libexec/piano-boot-quiet.sh', '--apply'],
                                    'RunAtLoad': True})
        rows5 = [(u, d, n, other_job if n.endswith('.plist') else data) for u, d, n, data in rows]
        r = run(tree, make_kit(root / 'kit-job', rows5, source_head=freeze), freeze)
        assert r.returncode == 1 and 'STALE piano-boot-quiet: /Library/LaunchDaemons/com.unixnu.piano-boot-quiet.plist' in r.stdout, r.stdout
        rows5 = [row for row in rows if not row[2].endswith('.plist')]
        r = run(tree, make_kit(root / 'kit-absent', rows5, source_head=freeze), freeze)
        assert r.returncode == 1 and 'ABSENT piano-boot-quiet: /Library/LaunchDaemons/com.unixnu.piano-boot-quiet.plist' in r.stdout, r.stdout

        # 6. A built unit cannot be compared by bytes: its changed sources are listed, and fail only with --strict.
        tip2 = tree.commit({'package/include/Tool.h': '#define TOOL 2\n'}, 'tool input')
        kit6 = make_kit(root / 'kit-built', fresh_rows, source_head=tip)
        r = run(tree, kit6, tip2)
        assert r.returncode == 0 and 'CHANGED piano-tool:' in r.stdout and 'package/include/Tool.h' in r.stdout, r.stdout
        assert run(tree, kit6, tip2, '--strict').returncode == 1
        j = json.loads(run(tree, kit6, tip2, '--json').stdout)
        assert j['fail'] == 0 and [f['kind'] for f in j['findings']] == ['CHANGED'], j

        # 7. Inputs that cannot be read are exit 2, never a PASS.
        assert run(tree, root / 'nothing-here', tip).returncode == 2
        assert run(tree, kit, 'no-such-commit').returncode == 2
        (root / 'kit-bad/ul-x/live/staging').mkdir(parents=True)
        (root / 'kit-bad/ul-x/live/staging/manifest.tsv').write_text('unit\tonly\tthree\n')
        assert run(tree, root / 'kit-bad', tip).returncode == 2

    print('ALL 7 HOST TESTS PASSED (check-kit-trunk-userland.py)')


if __name__ == '__main__':
    main()
