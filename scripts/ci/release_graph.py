#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Local source keys and test evidence for the native Piano pair.

The graph deliberately includes whole source groups. A header included through a
generated file, macro or another translation unit must still invalidate the link.
Tree entries cover names, modes and object IDs without reading private build trees.
Only the final, private receipt contains local input and product hashes.
"""
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from repo_manifest import load_manifest

# Topological order. Keep the shared ABI and generators upstream of both products.
GROUPS = {
    'inputs': (),
    'kernel': ('inputs',),
    'drivers': ('kernel',),
    'desktop': ('inputs', 'drivers'),
    'collection': ('kernel', 'drivers'),
    'pair': ('collection', 'desktop'),
}
ROOTS = ('board.toml', 'unixnu.lock', 'feeds.toml', 'configs', 'data', 'dts', 'patches',
         'scripts', 'tooling', 'package', 'firmware', '.github/workflows', 'Makefile',
         'VERSION', 'userland', 'userspace', 'packaging', 'pins', 'third_party')


def group(path):
    # A template can supply a generated shared header even when the generator
    # lives in one product's subtree. Check it before choosing a path group.
    if re.search(r'\.(?:h|hh|hpp|hxx|inc|inl|ipp|tpp|def)(?:\.in)?$', path, re.I):
        return 'inputs'
    if path.startswith(('tooling/benchmarks/', 'tooling/userland/', 'tooling/native/', 'userspace/', 'userland/')):
        return 'desktop'
    if path.startswith(('tooling/persist/', 'tooling/release/', 'tooling/pool/')):
        return 'pair'
    if path.startswith(('tooling/kernel/', 'patches/k27/', 'patches/k273/')):
        return 'kernel'
    if path.startswith('package/'):
        return 'drivers'
    # Layout, KC keep list, native descriptors and shared tools can affect the
    # kernel recipe itself. Unknown shared inputs invalidate everything.
    return 'inputs'


def canonical(obj):
    return (json.dumps(obj, sort_keys=True, separators=(',', ':'), allow_nan=False) + '\n').encode()


def digest(data):
    return hashlib.sha256(data).hexdigest()


def git(root, *args):
    return subprocess.check_output(['git', '-C', root, *args])


def revision(root, ref):
    return git(root, 'rev-parse', '--verify', '--end-of-options', ref + '^{commit}').decode().strip()


def changed_paths(root, base, head, tracked):
    if not base:
        return sorted(tracked), []
    # The endpoint diff alone loses a change reverted during the release.
    history = git(root, 'log', '--format=', '--name-only', '--no-renames', '--diff-merges=first-parent',
                  '-z', f'{base}..{head}', '--', *ROOTS)
    endpoints = git(root, 'diff', '--name-only', '--no-renames', '-z', base, head, '--', *ROOTS)
    paths = {os.fsdecode(p) for p in (history + b'\0' + endpoints).split(b'\0') if p}
    return sorted(paths), sorted(paths - tracked)


def registrations(root, tests, skips):
    runnable = set(tests) - skips.keys()
    stale = set(skips) - set(tests)
    suites = {}
    for path, reason in skips.items():
        if reason.startswith('SUITE:'):
            owner = reason.split()[1] if len(reason.split()) > 1 else ''
            if owner == 'scripts/ci/adreno830-host.py' and (root / owner).is_file():
                owner = 'package/PianoA830/adreno830/tests/run-host-tests.py'
            if owner not in runnable:
                stale.add(path)
            else:
                suites[path] = owner
    return runnable, suites, stale


def suite_references(root, runnable, candidates):
    """Record literal source references in adjacent runnable wrappers separately
    from declarations. This is static registration evidence, never a test result.
    """
    by_folder = {}
    for path in candidates:
        by_folder.setdefault(Path(path).parent, set()).add(Path(path).name)
    references = {}
    for name in sorted(runnable):
        path = Path(name)
        members = by_folder.get(path.parent)
        if not members or path.suffix not in ('.py', '.sh'):
            continue
        text = (root / path).read_text(errors='replace')
        lines = [line.split('#', 1)[0] for line in text.splitlines()]
        recipe = '\n'.join(lines).replace('\\\n', ' ')
        tokens = set(re.findall(r'[\w.-]+', recipe))
        mentioned = members & tokens
        if path.suffix == '.sh':
            # Wrappers such as NativeUfs compile "$T/$t.cpp" for a list of
            # test stems. Require the source expansion as well as the loop.
            for var, names in re.findall(r'\bfor\s+(\w+)\s+in\s+([^;\n]+);\s*do\b', recipe):
                for suffix in re.findall(r'\$' + re.escape(var) + r'(\.\w+)\b', recipe):
                    mentioned.update(members.intersection(stem + suffix for stem in names.split()))
            for stem in re.findall(r'^\s*run_test\s+([\w.-]+)', recipe, re.M):
                mentioned.update(p for p in members if Path(p).stem == stem)
        for member in mentioned:
            references.setdefault((path.parent / member).as_posix(), []).append(name)
    return references


def classify(root, inventory, runnable, candidates, skips):
    """Resolve declarations at this checkout. Static mentions alone stay references."""
    suites, copies, unavailable, obsolete = {}, {}, {}, {}
    if inventory:
        for path in candidates:
            if path in inventory.UNAVAILABLE:
                unavailable[path] = inventory.UNAVAILABLE[path]
            elif path in inventory.OBSOLETE:
                obsolete[path] = inventory.OBSOLETE[path]
            elif path in inventory.COPIES:
                original = inventory.COPIES[path]
                if original in candidates and (root / path).read_bytes() == (root / original).read_bytes():
                    copies[path] = original
        # Include old HEADER entries with a working generator in the owning wrapper.
        sources = candidates | {p for p, why in skips.items() if why.startswith('HEADER:')}
        for path in sources & inventory.SUITES.keys():
            owner, token = inventory.SUITES[path]
            if owner not in runnable:
                continue
            lines = (root / owner).read_text().splitlines()
            if any(token in line.split('#', 1)[0] for line in lines):
                suites[path] = owner
    return suites, copies, unavailable, obsolete


def resolve(root, tests, skips, unregistered, inventory=None):
    """Use the same ownership rules for a local listing and a clean release."""
    runnable, suites, stale = registrations(root, tests, skips)
    # This runner discovers these names itself. Keep the declaration tied to
    # the actual glob so that removal of the loop exposes the sources again.
    gpu = 'package/PianoA830/adreno830/tests/run-host-tests.py'
    if gpu in runnable:
        recipe = (root / gpu).read_text()
        for path in unregistered:
            if (Path(path).parent == Path(gpu).parent and Path(path).match('test_*.c*')
                    and "TESTS.glob('test_*.c*')" in recipe):
                suites[path] = gpu
            elif path in ('package/PianoPower/tests/test_sm8750_scm.c',
                          'package/PianoA830/adreno830/tests/adreno_display_lease_host.cpp') and Path(path).name in recipe:
                suites[path] = gpu
    candidates = set(unregistered) - suites.keys()
    members, copies, unavailable, obsolete = classify(root, inventory, runnable, candidates, skips)
    suites.update(members)
    pending = candidates - suites.keys() - copies.keys() - unavailable.keys() - obsolete.keys()
    # A broken explicit association must not silently downgrade to a text hit.
    references = suite_references(root, runnable, pending - inventory.SUITES.keys() if inventory else pending)
    return runnable, {
        'suites': suites, 'references': references, 'stale': sorted(stale),
        'unregistered': sorted(pending - references.keys()),
        'duplicates': copies, 'unavailable': unavailable, 'obsolete': obsolete,
    }


def plan(root, base, tests, skips, unregistered, inventory=None):
    head = revision(root, 'HEAD')
    base = revision(root, base) if base else None
    if (git(root, 'diff', '--name-only', '-z', head, '--', *ROOTS)
            or git(root, 'ls-files', '--others', '--exclude-standard', '-z', '--', *ROOTS)):
        raise ValueError('dirty build inputs, build from a clean revision')
    board = load_manifest(root / 'board.toml')['board']
    modules = (root / 'configs/k27-native-kexts.txt').read_text().splitlines()
    files = {name: [] for name in GROUPS}
    tracked = set()
    for row in git(root, 'ls-tree', '-rz', head, '--', *ROOTS).split(b'\0'):
        if row:
            identity, path = os.fsdecode(row).split('\t', 1)
            tracked.add(path)
            files[group(path)].append((path, identity))
    changed, removed = changed_paths(root, base, head, tracked)
    affected = {group(path) for path in changed}
    keys = {}
    for name, dependencies in GROUPS.items():
        if affected.intersection(dependencies):
            affected.add(name)
        keys[name] = digest(canonical([name, files[name], [keys[d] for d in dependencies]]))
    runnable, details = resolve(root, tests, skips, unregistered, inventory)
    suites, references = details['suites'], details['references']
    # Detect turning a previously runnable test into an exclusion, even when
    # the only edited file was the skip list.
    newly_skipped = set(skips).intersection(changed) - suites.keys() if base else set()
    skip_file = 'scripts/ci/self-tests.skip'
    if base and skip_file in changed:
        old = set()
        if git(root, 'ls-tree', base, '--', skip_file):
            for line in git(root, 'show', base + ':' + skip_file).decode().splitlines():
                path, _, reason = line.partition('#')
                if path.strip() and not reason.strip().startswith('SUITE:'):
                    old.add(path.strip())
        newly_skipped.update(set(skips) - suites.keys() - old)
    selected = {p for p in runnable if group(p) in affected or p.startswith('scripts/ci/')}
    if inventory:
        for path in inventory.CONSUMERS.keys() & set(changed):
            selected.update(runnable.intersection(inventory.CONSUMERS[path]))
    # KC and recipe tests cover composed outputs as well as their own sources.
    selected.update(p for p in runnable if p.startswith(('tooling/kc/', 'tooling/k27/', 'tooling/k273/'))
                    and 'collection' in affected)
    selected.update(suites[p] for p in suites if group(p) in affected)
    selected.update(owner for path, owners in references.items() if group(path) in affected for owner in owners)
    return {'revision': head, 'base': base, 'board': board['name'], 'soc': board['soc'],
            'modules': [line.split('#')[0].strip() for line in modules if line.split('#')[0].strip()],
            'line': 'k273', 'pins': digest((root / 'unixnu.lock').read_bytes()),
            'keys': keys, 'changed': changed, 'removed': removed, 'affected': sorted(affected),
            'selected': sorted(selected), 'excluded': skips, **details,
            'newly_skipped': sorted(newly_skipped),
            'tiers': {'T1': 'public', 'T2': 'authorized local only', 'T3': 'unavailable'}}


def certify(plan, reports):
    results = {}
    for report in reports:
        if plan != report['plan']:
            raise ValueError('stale coverage plan or inputs')
        for path, status in report['results'].items():
            if path in results:
                raise ValueError(f'duplicate result for {path}')
            results[path] = status
    problems = list(plan['stale']) + plan['newly_skipped']
    # Preserve the release check for changes to sources with no executable evidence.
    changed = set(plan['changed'])
    problems.extend(changed.intersection(plan['unregistered']))
    if plan['base']:
        problems.extend(changed.intersection(plan['unavailable']))
        problems.extend(changed.intersection(plan['obsolete']))
    problems.extend(p for p in plan['selected'] if results.get(p) != 'pass')
    problems.extend(p for p in plan['removed'] if re.search(r'/(?:tests?/|test[-_]|run-.*host)', p))
    if not plan['selected'] or problems:
        raise ValueError('incomplete release coverage: ' + ', '.join(sorted(set(problems))))
    return {'revision': plan['revision'], 'keys': plan['keys'], 'pins': plan['pins'],
            'board': plan['board'], 'soc': plan['soc'], 'line': plan['line'],
            'plan_sha256': digest(canonical(plan)), 'passed': plan['selected']}
