#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The kext objects of one builder run, kept under a key of everything that run reads.

    kext-cache.py get KEXT BUILDER    restore KEXT's outputs into out/ (exit 0), or start a recorded run (exit 1)
    kext-cache.py put KEXT BUILDER    keep what the builder wrote since `get`
    kext-cache.py key KEXT BUILDER    print the key and its parts

tooling/k27/build-native-image.sh calls it around each builder when PIANO_KEXT_CACHE names the folder. A builder runs its host
suites before it compiles, so a hit stands for "these inputs passed". The checkout must be clean: the key takes git's ids.
Builders may run side by side (tooling/pipeline/builds.py): every kext has its own start marker under out/kext-cache/, its
outputs are kept to its own names, and cache entries are restored or written under a per-kext lock.

The key: the builder; the kext's package and every repository path that the builder and the package's test scripts name (a folder
counts whole); what those sources include, file by file, wherever a tracked file has that name; the shared parts of tooling/k27 and tooling/kc; the environment inputs, files by
their bytes; the host compiler; and the kernel for a builder that reads it.
"""
import contextlib
import fcntl
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

sys.dont_write_bytecode = True
from pipelib import clone_file, digest_of, git, remove, sha256, tree_ids

ROOT = Path.cwd()
OUT = ROOT / 'out'
MARKS = OUT / 'kext-cache'       # one start marker per kext: builders may run side by side (tooling/pipeline/builds.py)
WATCHED = ('native-kexts', 'k27', 'firmware')
NOT_INPUTS = {'PIANO_KC_ONLY', 'PIANO_KC_OUT', 'PIANO_STOP_AFTER', 'PIANO_KEXT_CACHE', 'PIANO_KEXT_JOBS', 'PIANO_PIPELINE_CONFIG',
              'K27_KERNEL', 'PIANO_KEXT_LIST', 'PIANO_TEST_NO_REAL_DEVICE', 'K27_BUILD_ROOT'}
PATH = re.compile(r'(?:package|tooling|configs|firmware|patches|data|scripts)/[\w.+/-]+')
INCLUDE = re.compile(r'^\s*#\s*(?:include|import)\s*["<]([^">]+)[">]', re.M)
SOURCE = {'.c', '.cc', '.cpp', '.h', '.hpp', '.inc', '.m', '.mm', '.s', '.S', '.def'}


def existing(path):
    """The longest leading part of PATH that exists, at least two names deep."""
    parts = path.strip('/').split('/')
    while len(parts) > 1:
        if (ROOT / '/'.join(parts)).exists():
            return '/'.join(parts)
        parts.pop()
    return None


def named_paths(script):
    """The repository paths a shell or Python file names outside its comments. A -I folder is searched, not read: `reached`
    follows the includes themselves."""
    text = '\n'.join(l for l in script.read_text(errors='replace').splitlines() if not re.match(r'\s*#', l))
    if script.suffix == '.sh':
        values = {}
        for name, value in re.findall(r'(?:^|[;&]\s*|\s)(\w+)=("[^"\n]*"|[^\s;"]+)', text):
            values.setdefault(name, value.strip('"'))
        for _ in range(3):
            text = re.sub(r'\$\{?(\w+)\}?', lambda m: values.get(m[1], m[0]) if m[1] != 'D' else 'ROOT', text)
        text = re.sub(r'-I\s*"?[^\s"]+"?', ' ', text)
        text = re.sub(r'\b\w+="?ROOT/package/\w+"?(?=[\s;]|$)', ' ', text)     # P=$D/package/X: its uses name the files
    found = {p for p in map(existing, PATH.findall(text)) if p}
    return found | {str(Path(p).parent) for p in found if '/tests/' in p and p.endswith(('.sh', '.py'))}


def reached(kext, script):
    """The files and folders one builder run can read, and the kexts whose outputs it reads."""
    tracked = [n for n in git(ROOT, 'ls-files', '-z', '--', 'package', 'firmware', 'tooling/k27', 'data', strip=False).split('\0') if n]
    by_name = {}
    for name in tracked:
        by_name.setdefault(name.rsplit('/', 1)[-1], []).append(name)
    whole = {f'package/{kext}'} | named_paths(script)
    whole = {p for p in whole if (ROOT / p).exists()}
    for name in tracked:     # the kext's own test scripts name what they read elsewhere
        if name.startswith(f'package/{kext}/') and name.endswith(('.py', '.sh')):
            whole |= named_paths(ROOT / name)
    inside = tuple(p + '/' for p in whole)
    todo, seen = [n for n in tracked if n in whole or n.startswith(inside)], set()
    while todo:
        name = todo.pop()
        if name in seen or Path(name).suffix not in SOURCE:
            continue
        seen.add(name)
        for include in INCLUDE.findall((ROOT / name).read_text(errors='replace')):
            tail = '/' + re.sub(r'^(\.\.?/)+', '', include)
            todo += [n for n in by_name.get(include.rsplit('/', 1)[-1], ()) if ('/' + n).endswith(tail)]
    return whole | seen, set(re.findall(r'out/native-kexts/(\w+)', script.read_text()))


# The KC gate's feature manifests are read when the collection is linked and checked (builds.py collection_key),
# never by a kext builder: editing one must not invalidate the compile key of every kext.
NOT_KEXT_INPUTS = frozenset(('tooling/kc/step36p6-fileset-features.json',))


def shared():
    """tooling/k27 and tooling/kc without the tests, the other builders, the other descriptors and the KC feature manifests."""
    names = git(ROOT, 'ls-files', '-z', '--', 'tooling/k27', 'tooling/kc', strip=False).split('\0')
    return {n for n in names if n and n not in NOT_KEXT_INPUTS
            and not re.search(r'/(test[-_]|build-native-(?!kext\.py)|check-native|tests?/|kext/)|\.md$', n)}


def listing(folder):
    """Every file below FOLDER by name, size and time: an SDK made again is another SDK."""
    found = []
    for top, folders, files in os.walk(folder):
        folders.sort()
        for name in sorted(files):
            info = os.lstat(os.path.join(top, name))
            found.append(f'{os.path.relpath(top, folder)}/{name} {info.st_size} {info.st_mtime_ns}')
    return '\n'.join(found)


def environment():
    for name, value in sorted(os.environ.items()):
        if name in NOT_INPUTS or name.endswith('_SERIAL') or not name.startswith(('PIANO_', 'K27_', 'K273_', 'KC_', 'IOMFB_')):
            continue
        path = Path(value) if value.startswith('/') else ROOT / value if '/' in value else None
        if path and path.is_file():
            value = sha256(path)
        elif path and path.is_dir():
            value = listing(path)
        yield f'env {name} {digest_of(value)[:16]}'     # the record names no private value


def key(kext, builder, chain=()):
    script = ROOT / f'tooling/k27/build-native-{builder}.sh'
    text = script.read_text()
    paths, others = reached(kext, script)
    parts = tree_ids(ROOT, 'HEAD', paths | shared() | {str(script.relative_to(ROOT)), f'tooling/k27/kext/{kext}.json'})
    parts += environment()
    parts.append(subprocess.run([os.environ.get('CXX', 'c++'), '--version'], capture_output=True, text=True).stdout)
    if re.search(r'\bK(27_K)?ERNEL\b', text) and os.environ.get('K27_KERNEL'):
        parts.append('kernel ' + sha256(os.environ['K27_KERNEL']))
    scripts = dict(re.findall(r'\b(\w+)\) b=([\w-]+)', (ROOT / 'tooling/k27/build-native-image.sh').read_text()))
    for other in sorted((others & set(scripts)) - {kext, *chain}):
        parts.append(f'kext {other} ' + digest_of(*key(other, scripts[other], (*chain, kext))))
    return parts


def rewrite(path, old, new):
    """Text outputs (objects.json, descriptors) name absolute paths of the checkout that wrote them."""
    if old == new or path.suffix not in ('.json', '.txt', '.d', '.log') or path.is_symlink():
        return
    data = path.read_bytes()
    if old.encode() in data:
        path.write_bytes(data.replace(old.encode(), new.encode()))


def owned(relative, kext, builder):
    """Whether an output belongs to KEXT's builder. Files under another kext's folder (or named after it) can be written
    while KEXT runs side by side with that kext: they stay out of KEXT's entry. A scratch path under out/k27 (a generated
    header cache such as iomfb-abi or kext-check) belongs to its single writer, whose wave runs alone."""
    parts = relative.split('/')
    if parts[0] in ('native-kexts', 'firmware'):
        return len(parts) > 1 and parts[1] == kext
    if parts[0] == 'k27' and len(parts) > 1:
        if parts[1] == 'kext':
            return len(parts) == 3 and parts[2].endswith('.json') and parts[2][:-5] == kext
        if parts[1].startswith('build-native-') and parts[1].endswith('.log'):
            return len(parts) == 2 and parts[1] == f'build-native-{builder}.log'
        return True
    return False


@contextlib.contextmanager
def cache_lock(cache, kext):
    """One writer (or restorer) per kext cache: two lanes may put the same key at the same time."""
    cache.mkdir(parents=True, exist_ok=True)
    with open(cache / f'.{kext}.lock', 'w') as stream:
        fcntl.flock(stream, fcntl.LOCK_EX)
        try:
            yield
        finally:
            fcntl.flock(stream, fcntl.LOCK_UN)


def mark_path(kext):
    return MARKS / f'{kext}.start'


def main():
    action, kext, builder = sys.argv[1:4]
    parts = key(kext, builder)
    name = digest_of(*parts)[:24]
    if action == 'key':
        print(name, *parts, sep='\n')
        return 0
    cache = Path(os.environ['PIANO_KEXT_CACHE'])
    entry = cache / kext / name
    if action == 'get':
        with cache_lock(cache, kext):
            if (entry / 'files.json').is_file():
                record = json.loads((entry / 'files.json').read_text())
                for relative, mode in record['files'].items():
                    clone_file(entry / 'out' / relative, OUT / relative)
                    rewrite(OUT / relative, record['root'], str(ROOT))
                    (OUT / relative).chmod(mode)
                os.utime(entry / 'files.json')
                print(f'{kext}: from the cache, {name}', file=sys.stderr)
                return 0
        mark = mark_path(kext)
        mark.parent.mkdir(parents=True, exist_ok=True)
        mark.write_text(kext)
        return 1
    mark = mark_path(kext)
    if not mark.is_file() or mark.read_text() != kext:
        raise SystemExit(f'kext-cache: put {kext} without its get')
    since, files = mark.stat().st_mtime_ns, {}
    for top in WATCHED:
        if not (OUT / top).is_dir():
            continue
        for path in sorted((OUT / top).rglob('*')):
            relative = str(path.relative_to(OUT))
            if 'host-tests/' in relative or not owned(relative, kext, builder):
                continue
            try:
                info = path.stat()
                if path.is_dir() or path.is_symlink() or info.st_mtime_ns < since:
                    continue
            except OSError:         # another builder may be replacing its own folder meanwhile
                continue
            files[relative] = info.st_mode & 0o777
    if not files:
        raise SystemExit(f'kext-cache: {kext} wrote nothing')
    with cache_lock(cache, kext):
        new = entry.with_name(f'{name}.{os.getpid()}.new')
        remove(new)
        for relative, mode in files.items():
            clone_file(OUT / relative, new / 'out' / relative)
            (new / 'out' / relative).chmod(mode)
        (new / 'files.json').write_text(json.dumps({'root': str(ROOT), 'files': files, 'inputs': parts}, indent=1))
        remove(entry)
        new.replace(entry)
        for old in sorted((e for e in entry.parent.iterdir() if (e / 'files.json').is_file()),
                          key=lambda e: (e / 'files.json').stat().st_mtime, reverse=True)[6:]:
            remove(old)
    return 0


if __name__ == '__main__':
    sys.exit(main())
