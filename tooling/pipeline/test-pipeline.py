#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""land, build and release on a scratch repository whose build scripts are stand-ins: no network, no tablet, no Apple input."""
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ENV = {k: v for k, v in os.environ.items() if not k.startswith(('GIT_', 'PIANO_'))}
ENV.update(GIT_AUTHOR_NAME='t', GIT_AUTHOR_EMAIL='t@example.invalid', GIT_COMMITTER_NAME='t', GIT_COMMITTER_EMAIL='t@example.invalid',
           GIT_CONFIG_GLOBAL='/dev/null', GIT_CONFIG_NOSYSTEM='1', PYTHONDONTWRITEBYTECODE='1')

SELF_TESTS = '''import subprocess, sys
from pathlib import Path
tests = [str(p) for p in sorted(Path('.').rglob('test-*.sh'))]
if '--list' in sys.argv:
    print('\\n'.join(f'run  sh {t}' for t in tests)); sys.exit()
only = [sys.argv[i + 1] for i, a in enumerate(sys.argv) if a == '--only']
bad = [t for t in tests if any(o in t for o in only) and subprocess.run(['bash', t]).returncode]
print('FAIL ' + ' '.join(bad)) if bad else None
sys.exit(bool(bad))
'''
PRIVACY = '''import subprocess, sys
added = subprocess.run(['git', 'diff', sys.argv[2]], capture_output=True, text=True).stdout
sys.exit('FAIL 1 hit' if 'SECRET' in added else 0)
'''
IMAGE = '''set -e
mkdir -p out/k27/kext out/native-kexts
for k in PianoOne PianoTwo; do
  case $k in PianoOne) b=piano-one ;; PianoTwo) b=piano-two ;; esac
  if python3 -B tooling/pipeline/kext-cache.py get $k $b; then continue; fi
  echo $k >> "$BUILT"
  bash tooling/k27/build-native-$b.sh
  python3 -B tooling/pipeline/kext-cache.py put $k $b
done
'''
BUILDER = '''P=$PWD/package/%s
if grep -q broken "$P/driver.cpp"; then echo "Error: %s host tests failed"; exit 1; fi
mkdir -p out/native-kexts/%s; { echo "$PWD"; cat "$P/driver.cpp"; } > out/native-kexts/%s/objects.json
'''


class Scratch(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='pipeline-')
        self.addCleanup(self.tmp.cleanup)
        self.top = Path(os.path.realpath(self.tmp.name))
        self.repo, self.built = self.top / 'repo', self.top / 'built.txt'
        self.built.touch()
        self.repo.mkdir()
        self.git('init', '-q', '-b', 'main')
        files = {'tooling/ci/check-licences.py': '', 'scripts/ci/self-tests.py': SELF_TESTS, 'scripts/ci/privacy-scan.py': PRIVACY,
                 'tooling/k27/build-native-image.sh': IMAGE, 'tooling/k27/render-native-kexts.py': '',
                 'tooling/k27/check-native-kexts.py': '', 'configs/k27-native-kexts.txt': 'PianoOne\nPianoTwo\n',
                 'tooling/kernel/daily-kernel.sh': 'exit 1\n', 'tooling/thing/test-thing.sh': '! grep -q broken tooling/thing/tool.sh\n',
                 'tooling/thing/tool.sh': 'ok\n', 'docs/a.md': 'one\n', '.gitignore': '/out/\n', 'CHANGELOG.md': '# Log\n\n## [1.0]\n\n- old\n'}
        for name in ('PianoOne', 'PianoTwo'):
            script = 'piano-' + name[5:].lower()
            files[f'package/{name}/driver.cpp'] = '#include "Shared.h"\n' if name == 'PianoOne' else 'two\n'
            files[f'tooling/k27/build-native-{script}.sh'] = BUILDER % ((name,) * 4)
            files[f'tooling/k27/kext/{name}.json'] = '{}'
        files['package/PianoLib/Shared.h'] = '// shared\n'
        for name in ('kext-cache.py', 'pipelib.py'):
            files[f'tooling/pipeline/{name}'] = (HERE / name).read_text()
        for name, text in files.items():
            self.write(name, text)
        self.git('add', '-A')
        self.git('commit', '-qm', 'start')
        self.git('checkout', '-q', '--detach')
        self.config = self.top / 'site.toml'
        self.config.write_text(f'repo = "{self.repo}"\nwork = "{self.top}/work"\n[env]\nBUILT = "{self.built}"\n')
        self.seed_kernel()

    def seed_kernel(self):
        sys.path.insert(0, str(HERE))
        import builds
        entry = self.top / 'work/cache/kernel' / builds.kernel_key(self.repo, 'main')
        entry.mkdir(parents=True)
        (entry / 'K.macho').write_text('kernel')
        (entry / 'record.json').write_text(json.dumps({'uuid': 'U', 'sha256': 'S', 'key': entry.name}))

    def write(self, name, text):
        path = self.repo / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)

    def git(self, *args):
        return subprocess.run(['git', '-C', self.repo, *args], check=True, capture_output=True, text=True, env=ENV).stdout.strip()

    def branch(self, name, files, base='main', message=None):
        self.git('checkout', '-q', '-B', name, base)
        for path, text in files.items():
            self.write(path, text)
        self.git('add', '-A')
        self.git('commit', '-qm', message or f'{name}: change')
        self.git('checkout', '-q', '--detach', 'main')

    def run_tool(self, tool, *args, env=None):
        return subprocess.run([sys.executable, '-B', HERE / tool, *map(str, args)], capture_output=True, text=True,
                              env={**ENV, 'PIANO_PIPELINE_CONFIG': str(self.config), **(env or {})})

    def land(self, *branches, **more):
        done = self.run_tool('land', *branches, **more)
        return done.returncode, done.stdout.splitlines(), done.stderr

    def subjects(self):
        return self.git('log', '--format=%s', 'main').splitlines()


class Land(Scratch):
    def test_green_ones_land_in_order_and_red_ones_stay(self):
        self.branch('a', {'docs/a.md': 'two\n'})
        self.branch('b', {'tooling/thing/tool.sh': 'broken\n'})
        self.branch('c', {'docs/c.md': 'c\n'})
        self.branch('d', {'docs/a.md': 'three\n'})
        before = self.git('rev-parse', 'b')
        code, lines, _ = self.land('a', 'b', 'c', 'd', 'nowhere')
        self.assertEqual(code, 1)
        self.assertEqual([l.split()[0] for l in lines], ['landed', 'red', 'landed', 'red', 'red'])
        self.assertIn('red b: self-tests: ', lines[1])
        self.assertIn('red d: rebase: conflict in docs/a.md', lines[3])
        self.assertIn('no such branch', lines[4])
        self.assertEqual(self.subjects(), ['c: change', 'a: change', 'start'])
        self.assertEqual(self.git('rev-list', '--merges', 'main'), '')
        self.assertEqual(self.git('rev-parse', 'b'), before)

    def test_licence_and_privacy_are_named(self):
        self.branch('p', {'docs/p.md': 'SECRET\n'})
        self.branch('l', {'tooling/ci/check-licences.py': 'raise SystemExit("FAIL no licence")'})
        _, lines, _ = self.land('p', 'l')
        self.assertIn('red p: privacy scan: ', lines[0])
        self.assertIn('red l: licence check: ', lines[1])

    def test_only_kexts_with_changed_inputs_are_built(self):
        self.branch('one', {'package/PianoTwo/driver.cpp': 'two b\n'})
        self.assertEqual(self.land('one')[0], 0)
        self.assertEqual(self.built.read_text().split(), ['PianoOne', 'PianoTwo'])
        self.built.write_text('')
        self.branch('shared', {'package/PianoLib/Shared.h': '// other\n'})
        self.assertEqual(self.land('shared')[0], 0)
        self.assertEqual(self.built.read_text().split(), ['PianoOne'], 'PianoOne includes the header, PianoTwo does not')
        self.built.write_text('')
        self.branch('doc', {'docs/x.md': 'x\n'})
        self.assertEqual(self.land('doc')[0], 0)
        self.assertEqual(self.built.read_text(), '')
        self.branch('bad', {'package/PianoTwo/driver.cpp': 'broken\n'})
        code, lines, _ = self.land('bad')
        self.assertEqual(code, 1)
        self.assertIn('red bad: kexts: ', lines[0])
        self.assertIn('PianoTwo host tests failed', lines[0])

    def test_the_checkout_that_has_the_trunk_follows(self):
        self.branch('a', {'docs/a.md': 'two\n'})
        self.git('checkout', '-q', 'main')
        self.assertEqual(self.land('a')[0], 0)
        self.assertEqual((self.repo / 'docs/a.md').read_text(), 'two\n')
        self.assertEqual(self.git('status', '--porcelain'), '')

    def test_an_exported_git_dir_does_not_reach_another_repository(self):
        other = self.top / 'other'
        subprocess.run(['git', 'init', '-q', '-b', 'main', other], check=True, env=ENV)
        self.branch('a', {'docs/a.md': 'two\n'})
        code, _, _ = self.land('a', env={'GIT_DIR': str(other / '.git'), 'GIT_WORK_TREE': str(other)})
        self.assertEqual(code, 0)
        self.assertEqual(self.subjects()[0], 'a: change')
        self.assertFalse((other / '.git/refs/heads/main').exists())

    def test_queue(self):
        queue = self.top / 'queue'
        queue.mkdir()
        self.branch('claude/x', {'docs/x.md': 'x\n'})
        self.branch('y', {'tooling/thing/tool.sh': 'broken\n'})
        (queue / 'job-x.done').write_text('claude/x\n')
        (queue / 'y.done').touch()
        self.assertEqual(self.run_tool('land', '--queue', queue, '--once').returncode, 0)
        self.assertEqual(self.subjects(), ['claude/x: change', 'start'])
        self.assertTrue((queue / 'landed/job-x').is_file())
        self.assertIn('red y: self-tests', (queue / 'red/y').read_text())
        self.assertEqual(list(queue.glob('*.done')), [])


if __name__ == '__main__':
    unittest.main()
