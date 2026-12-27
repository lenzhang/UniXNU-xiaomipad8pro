# SPDX-License-Identifier: GPL-2.0-or-later
"""The build steps `land` and `build` share: the kernel and the kext objects, both from a cache under their inputs."""
import json
import re
import shutil
import subprocess

from pipelib import Red, clone_file, digest_of, remove, run_logged, say, sha256, tree_ids, write_json

KERNEL_INPUTS = ('patches/k27', 'patches/k273', 'patches/armcpu', 'tooling/kernel', 'tooling/kc/kc_layout.py', 'tooling/repro')
KEXT_INPUTS = ('package/', 'tooling/k27/', 'tooling/kc/', 'configs/k27-native-kexts.txt', 'data/', 'firmware/', *KERNEL_INPUTS)


def kernel_key(repo, commit):
    return digest_of(*tree_ids(repo, commit, KERNEL_INPUTS))[:24]


def ensure_kernel(site, src, commit, logs):
    """(kernel, its record) for COMMIT, checked out in SRC. Built only when no kept kernel has these inputs."""
    key = kernel_key(src, commit)
    entry = site.cache / 'kernel' / key
    record = entry / 'record.json'
    if not record.is_file():
        say(f'kernel {key}: building')
        root = site.work / 'kernel-build'
        remove(root)
        log = logs / 'kernel.log'
        seconds = run_logged(['bash', 'tooling/kernel/daily-kernel.sh'], log, src,
                             site.build_env(src, {**site.section('kernel_env', src=src), 'K27_BUILD_ROOT': str(root)}), 'kernel')
        built = next((l for l in reversed(log.read_text().splitlines()) if l.startswith('/')), '')
        new = entry.with_name(key + '.new')
        remove(new)
        new.mkdir(parents=True)
        subprocess.run(['strip', '-S', '-o', str(new / 'K.macho'), built], check=True, capture_output=True)
        for beside in root.rglob('kernel.build-record.json'):
            shutil.copy2(beside, new)
        kept = keep_kernel(new, key, tree_ids(src, commit, KERNEL_INPUTS), seconds)
        new.replace(entry)
        remove(root)
        say(f"kernel {key}: {kept['uuid']} in {seconds:.0f} s")
    return entry / 'K.macho', json.loads(record.read_text())


def kernel_uuid(path):
    out = subprocess.run(['dwarfdump', '--uuid', str(path)], capture_output=True, text=True).stdout
    found = re.search(r'[0-9A-F]{8}(?:-[0-9A-F]{4}){3}-[0-9A-F]{12}', out)
    if not found:
        raise Red(f'{path}: no kernel UUID')
    return found[0]


def keep_kernel(folder, key, inputs, seconds=None):
    record = {'key': key, 'inputs': inputs, 'sha256': sha256(folder / 'K.macho'), 'uuid': kernel_uuid(folder / 'K.macho'),
              'seconds': seconds}
    write_json(folder / 'record.json', record)
    return record


def seed_kernel(site, src, commit, kernel):
    """Keep a kernel that is already built from COMMIT's inputs (the lead's one-time migration step)."""
    key = kernel_key(src, commit)
    entry = site.cache / 'kernel' / key
    entry.mkdir(parents=True, exist_ok=True)
    clone_file(kernel, entry / 'K.macho')
    return keep_kernel(entry, key, tree_ids(src, commit, KERNEL_INPUTS))


def lane(site, src, kernel, logs, **extra):
    """Run the kext builders (through the cache) and, without PIANO_STOP_AFTER=kexts, link and check the collection."""
    remove(src / 'out')
    (src / 'out/inputs').mkdir(parents=True)
    collection = site.section('collection_env', src=src)
    for target, source in site.section('inputs').items():
        clone_file(source, src / 'out/inputs' / target)
    cache = site.cache / 'kexts'
    cache.mkdir(parents=True, exist_ok=True)
    cache.chmod(0o700)      # some builders' outputs hold a unit owner's private firmware settings
    env = site.build_env(src, {**collection, 'PIANO_KC_ONLY': '1', 'PIANO_KEXT_CACHE': str(cache), 'K27_KERNEL': str(kernel), **extra})
    return run_logged(['bash', 'tooling/k27/build-native-image.sh'], logs / 'kexts.log', src, env, 'kexts')


def check_native(site, src, logs):
    """check-native-kexts on the listed kexts' descriptors, as the collection takes them."""
    names = [l.split('#')[0].strip() for l in (src / 'configs/k27-native-kexts.txt').read_text().splitlines()]
    names = [n for n in names if n]
    env = site.build_env(src)
    run_logged(['python3', '-B', 'tooling/k27/render-native-kexts.py', '--repo', src, '--out-root', src / 'out', *names],
               logs / 'render-kexts.log', src, env, 'render-native-kexts')
    run_logged(['python3', '-B', 'tooling/k27/check-native-kexts.py', src, *(src / f'out/k27/kext/{n}.json' for n in names)],
               logs / 'check-native-kexts.log', src, env, 'check-native-kexts')
