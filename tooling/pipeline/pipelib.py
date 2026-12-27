# SPDX-License-Identifier: GPL-2.0-or-later
"""What the pipeline commands (land, build, install, release) share: the site file, git without a surprise, locks, hashes.

The site file names what one Mac has and the repository must not: folders, private inputs, the units' ledger names. It is
private/pipeline/site.toml of the main checkout, or PIANO_PIPELINE_CONFIG. docs/pipeline.md lists its keys.
"""
import contextlib
import fcntl
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import time
import tomllib
from pathlib import Path

HERE = Path(__file__).resolve().parent
TOP = HERE.parents[1]


class Red(Exception):
    """A named check or build step that did not pass."""


def say(text):
    print(f"{time.strftime('%H:%M:%S')} {text}", file=sys.stderr, flush=True)


def clean_env(extra=None):
    """The caller's environment without GIT_*: a test or a hook that exports GIT_DIR must not aim git at another repository."""
    env = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}
    env['GIT_TERMINAL_PROMPT'] = '0'
    env.update(extra or {})
    return env


def git(repo, *args, check=True, env=None, strip=True):
    done = subprocess.run(['git', '-C', str(repo), '-c', 'core.hooksPath=/dev/null', *map(str, args)],
                          capture_output=True, text=True, env=clean_env(env))
    if check and done.returncode:
        raise Red(f'git {args[0]}: {(done.stderr or done.stdout).strip()[-200:] or "failed"}')
    return (done.stdout.strip() if strip else done.stdout) if check else done


def commit_of(repo, name):
    return git(repo, 'rev-parse', '--verify', '--quiet', '--end-of-options', f'{name}^{{commit}}')


def borrow(repo, tree):
    """Make TREE a repository of its own that reads REPO's objects: what runs in it cannot move a ref of REPO. (`clone --shared`
    copies instead when REPO is shallow, and then misses every later commit.)"""
    if not (tree / '.git').exists():
        tree.mkdir(parents=True, exist_ok=True)
        git(tree, 'init', '-q')
    objects = git(repo, 'rev-parse', '--path-format=absolute', '--git-path', 'objects')
    (tree / '.git/objects/info/alternates').write_text(objects + '\n')
    shallow = Path(git(repo, 'rev-parse', '--path-format=absolute', '--git-path', 'shallow'))
    if shallow.is_file():
        shutil.copyfile(shallow, tree / '.git/shallow')


def advance(site, src, tip, new):
    """Move the trunk from TIP to NEW, or say that it moved meanwhile. A checkout that has the trunk follows with its files."""
    git(src, 'update-ref', 'refs/heads/pipeline-next', new)
    git(site.repo, 'fetch', '-q', '--no-tags', src, 'refs/heads/pipeline-next')
    ref = f'refs/heads/{site.trunk}'
    if commit_of(site.repo, ref) != tip:
        return False
    where, tree = None, None
    for line in git(site.repo, 'worktree', 'list', '--porcelain').splitlines():
        if line.startswith('worktree '):
            tree = line[9:]
        elif line == f'branch {ref}':
            where = tree
    if where:
        done = git(where, 'merge', '-q', '--ff-only', new, check=False)
        if done.returncode:
            raise Red(f'fast-forward: {where} refuses: {done.stderr.strip()[-200:]}')
        return True
    return git(site.repo, 'update-ref', ref, new, tip, check=False).returncode == 0


def sha256(path):
    with open(path, 'rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def digest_of(*parts):
    return hashlib.sha256('\n'.join(map(str, parts)).encode()).hexdigest()


def write_json(path, data):
    path = Path(path)
    new = path.with_name(path.name + '.new')
    new.write_text(json.dumps(data, indent=2, sort_keys=True) + '\n')
    new.replace(path)


def remove(path):
    """Delete a tree this pipeline made (sealed kits have read-only folders)."""
    path = Path(path)
    if path.is_symlink() or path.is_file():
        path.unlink()
    elif path.exists():
        subprocess.run(['chmod', '-R', 'u+rwX', str(path)], check=False, stderr=subprocess.DEVNULL)
        shutil.rmtree(path)


def clone_file(source, target):
    """An APFS clone when both are on one volume, else a copy."""
    target = Path(target)
    target.parent.mkdir(parents=True, exist_ok=True)
    if subprocess.run(['cp', '-cp', str(source), str(target)], capture_output=True).returncode:
        shutil.copy2(source, target)


class Site:
    def __init__(self, path=None):
        path = Path(path or os.environ.get('PIANO_PIPELINE_CONFIG') or self.main_checkout() / 'private/pipeline/site.toml')
        if not path.is_file():
            raise SystemExit(f'no site file {path} (docs/pipeline.md)')
        self.path, self.data = path, tomllib.loads(path.read_text())
        self.repo = Path(self.text('repo'))
        self.trunk = self.data.get('trunk', 'main')
        self.work = Path(self.text('work'))
        self.ready = Path(self.text('ready', '{repo}/out/ready'))
        self.cache = Path(self.text('cache', '{work}/cache'))
        self.ledgers = Path(self.text('ledgers', '{repo}/out/persistent'))
        self.jobs = int(self.data.get('jobs', 4))
        for folder in (self.work, self.cache):
            folder.mkdir(parents=True, exist_ok=True)

    @staticmethod
    def main_checkout():
        return Path(git(TOP, 'rev-parse', '--path-format=absolute', '--git-common-dir')).parent

    def expand(self, value, **names):
        names = {'repo': self.data['repo'], 'work': self.data.get('work', ''), 'home': str(Path.home()), **names}
        fill = lambda text: re.sub(r'\{(\w+)\}', lambda m: str(names.get(m[1], m[0])), text)
        return fill(fill(value))        # {work} may itself start with {repo}

    def text(self, key, default=None):
        value = self.data.get(key, default)
        if value is None:
            raise SystemExit(f'{self.path}: no {key}')
        return self.expand(value)

    def section(self, name, **names):
        return {k: self.expand(v, **names) if isinstance(v, str) else v for k, v in self.data.get(name, {}).items()}

    def pad(self, name):
        pads = self.data.get('pads', {})
        if name not in pads:
            raise SystemExit(f'{self.path}: no pads.{name}')
        return {k: self.expand(v) if isinstance(v, str) else v for k, v in pads[name].items()}

    def build_env(self, src, extra=None, driver=False):
        """The builders' environment: the site's [env] over the caller's, with no unit serial and no real device. DRIVER adds the
        Mac's private settings (env_file: where the firmware and signing inputs of the kext builders are)."""
        env = clean_env()
        if driver and 'env_file' in self.data:
            out = subprocess.run(['bash', '-c', 'set -a; . "$1" >/dev/null 2>&1; exec env -0', 'bash', self.text('env_file')],
                                 env=env, capture_output=True, check=True).stdout
            env = clean_env(dict(item.split('=', 1) for item in out.decode().split('\0') if '=' in item))
        env.update(self.section('env', src=src))
        for name in ('PIANO_SERIAL', 'PIANO_HW_SERIAL', 'PIANO_DEVICE_SERIAL'):
            env.pop(name, None)
        env.update(PIANO_TEST_NO_REAL_DEVICE='1', JOBS=str(self.jobs), PYTHONDONTWRITEBYTECODE='1')
        env.update(extra or {})
        return env

    @contextlib.contextmanager
    def lock(self, name, wait=True):
        """One holder at a time on this Mac; the kernel drops it when the holder dies."""
        with open(self.work / f'{name}.lock', 'w') as stream:
            try:
                fcntl.flock(stream, fcntl.LOCK_EX | (0 if wait else fcntl.LOCK_NB))
            except BlockingIOError:
                raise SystemExit(f'another {name} is running') from None
            yield

    def tree(self, name, commit):
        """This pipeline's own checkout NAME at COMMIT."""
        tree = self.work / name
        borrow(self.repo, tree)
        git(tree, 'rebase', '--abort', check=False)
        git(tree, 'checkout', '-q', '--force', '--detach', commit)
        git(tree, 'clean', '-qfd')
        return tree


def run_logged(command, log, cwd, env, what):
    """Run COMMAND at low priority with its output in LOG; Red with the last line that says why."""
    log = Path(log)
    log.parent.mkdir(parents=True, exist_ok=True)
    start = time.time()
    with open(log, 'w') as stream:
        code = subprocess.run(['nice', '-n', '19', *map(str, command)], cwd=cwd, env=env, stdin=subprocess.DEVNULL,
                              stdout=stream, stderr=subprocess.STDOUT).returncode
    seconds = time.time() - start
    if code:
        lines = [line for line in log.read_text(errors='replace').splitlines() if line.strip()]
        why = next((l for l in reversed(lines) if re.search(r'\bFAIL|[Ee]rror|assert|not |no ', l)), lines[-1] if lines else '')
        raise Red(f'{what}: exit {code}: {why.strip()[:200]} (log {log})')
    return seconds


def changed_paths(repo, base, tip):
    return [p for p in git(repo, 'diff', '--name-only', '--no-renames', '-z', base, tip, strip=False).split('\0') if p]


def tree_ids(repo, commit, paths):
    """`mode type id path` of each path that exists at COMMIT (a folder is its tree id)."""
    out = git(repo, 'ls-tree', '-z', commit, '--', *sorted(set(paths)), strip=False) if paths else ''
    return [line for line in out.split('\0') if line]
