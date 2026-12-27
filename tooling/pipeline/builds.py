# SPDX-License-Identifier: GPL-2.0-or-later
"""The build steps `land` and `build` share: the kernel and the kext objects, both from a cache under their inputs."""
import json
import re
import shutil
import subprocess
import sys
import uuid
from pathlib import Path

from pipelib import Red, clone_file, commit_of, digest_of, git, remove, run_logged, say, sha256, tree_ids, write_json

KERNEL_INPUTS = ('patches/k27', 'patches/k273', 'patches/armcpu', 'tooling/kernel', 'tooling/kc/kc_layout.py', 'tooling/repro')
BUNDLE_INPUTS = ('tooling/metal', 'tooling/pipeline/bundle.sh', 'package/PianoA830/kits', 'package/NativeSoftMetal', 'package/include',
                 'tooling/k27/plugin-name.py', 'tooling/k27/check-gpu-abi-match.py', 'tooling/k27/probe.sh',
                 'tooling/kernel/build-kernel.py')
BUNDLE_HEADERS = ('package/PianoA830', 'package/NativeGopDisplay')      # it reads the drivers' headers, not their code
KEXT_INPUTS = ('package/', 'tooling/k27/', 'tooling/kc/', 'configs/k27-native-kexts.txt', 'data/', 'firmware/', *KERNEL_INPUTS)


def kernel_key(repo, commit):
    return digest_of(*tree_ids(repo, commit, KERNEL_INPUTS))[:24]


def ensure_kernel(site, src, commit, logs):
    """(kernel, its record) for COMMIT, checked out in SRC. Built only when no kept kernel has these inputs; the build
    root persists so build-kernel.py keeps its staged XNU and object tree and only recompiles what a patch changed."""
    key = kernel_key(src, commit)
    entry = site.cache / 'kernel' / key
    record = entry / 'record.json'
    if not record.is_file():
        say(f'kernel {key}: building')
        root = site.work / 'kernel-build'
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
        uuid_ = kernel_uuid(new / 'K.macho')
        write_json(new / 'record.json', {'key': key, 'inputs': tree_ids(src, commit, KERNEL_INPUTS), 'sha256': sha256(new / 'K.macho'),
                                         'uuid': uuid_, 'seconds': round(seconds)})
        remove(entry)
        new.replace(entry)
        say(f'kernel {key}: {uuid_} in {seconds:.0f} s')
    return entry / 'K.macho', json.loads(record.read_text())


def kernel_uuid(path):
    out = subprocess.run(['dwarfdump', '--uuid', str(path)], capture_output=True, text=True).stdout
    found = re.search(r'[0-9A-F]{8}(?:-[0-9A-F]{4}){3}-[0-9A-F]{12}', out)
    if not found:
        raise Red(f'{path}: no kernel UUID')
    return found[0]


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
    env = site.build_env(src, {**collection, 'PIANO_KC_ONLY': '1', 'PIANO_KEXT_CACHE': str(cache), 'K27_KERNEL': str(kernel), **extra}, driver=True)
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


def _matching_ids(repo, commit, roots, suffixes):
    out = git(repo, 'ls-tree', '-r', '-z', commit, '--', *roots, strip=False)
    return [line for line in out.split('\0') if line and Path(line.split('\t', 1)[1]).suffix in suffixes]


BUNDLE_RUST_FILES = (
    'tooling/metal/direct-a830/build-air.sh',
    'tooling/metal/direct-a830/rt/air.rs',
    'tooling/metal/direct-a830/gfx/air.rs',
    'tooling/metal/direct-a830/render/air.rs',
    'tooling/metal/direct-a830/render/GraphicsSpecialization.rs',
    'tooling/metal/direct-a830/render/graphics-texel-buffer.patch',
    'tooling/metal/direct-a830/render/standalone-stage.patch',
    'tooling/metal/c179/bridge-inputs/arm64e-apple-darwin.json',
    'tooling/metal/c179/direct/NAMLibraryAir.rs',
)
BUNDLE_RUST_DIRS = ('tooling/metal/direct-a830/air', 'tooling/metal/translator-rebase/fork',
                    'tooling/metal/nam-ssbo-range/source/bridge-inputs/patches')
BUNDLE_MESA_FILES = ('tooling/metal/direct-a830/build.sh', 'tooling/metal/direct-a830/mesa-build.patch',
                     'tooling/metal/direct-a830/meson.build')
BUNDLE_MESA_DIRS = ('tooling/metal/direct-a830/mesa-ir3',)
BUNDLE_DIRECT_FILES = ('tooling/metal/direct-a830/build.sh', 'tooling/metal/direct-a830/build-air.sh',
                       'tooling/metal/direct-a830/meson.build', 'tooling/metal/turnip-a830/frontend/NativeAdrenoDirectShared.h',
                       'tooling/metal/translator-rebase/sweep/corpus.py',
                       'package/PianoA830/adreno830/NativeAdrenoABI.h', 'package/PianoA830/board/PianoGpuInputs.h',
                       'package/PianoA830/kits/AdrenoPM4/AdrenoPM4.h', 'package/PianoA830/kits/AdrenoPM4/AdrenoPM4.c')
BUNDLE_DIRECT_DIRS = ('tooling/metal/direct-a830', 'tooling/metal/c179/direct', 'tooling/metal/turnip-a830/frontend',
                      'package/PianoA830', 'package/NativeGopDisplay', 'package/NativeSoftMetal')
DIRECT_SUFFIXES = ('.c', '.cc', '.cpp', '.cxx', '.h', '.hh', '.hpp', '.inc', '.m', '.mm', '.S', '.rs')


def bundle_layers(repo, commit, env=None):
    """The four independently keyed layers of the GPU userland build of COMMIT: their persistent directories are reused
    while their own inputs are unchanged. A Direct C++ edit moves only `direct`."""
    options = sorted(f'{k}={v}' for k, v in (env or {}).items())
    rust = digest_of(*tree_ids(repo, commit, BUNDLE_RUST_FILES),
                     *_matching_ids(repo, commit, BUNDLE_RUST_DIRS, ('.rs', '.toml', '.lock', '.patch')))[:24]
    mesa = digest_of(*tree_ids(repo, commit, BUNDLE_MESA_FILES),
                     *_matching_ids(repo, commit, BUNDLE_MESA_DIRS, ('.patch',)), *options)[:24]
    shader = digest_of(*_matching_ids(repo, commit, ('tooling/metal/direct-a830',), ('.metal',)))[:24]
    direct = digest_of(*tree_ids(repo, commit, BUNDLE_DIRECT_FILES),
                       *_matching_ids(repo, commit, BUNDLE_DIRECT_DIRS, DIRECT_SUFFIXES),
                       *_matching_ids(repo, commit, ('tooling/metal/c179/direct',), ('.patch',)))[:24]
    return {'rust': rust, 'mesa': mesa, 'shader': shader, 'direct': direct}


def ensure_bundle(site, commit, logs):
    """The staged GPU userland of COMMIT, kept under its inputs; the four build layers persist under their own keys."""
    headers = [l for l in git(site.repo, 'ls-tree', '-r', '-z', commit, '--', *BUNDLE_HEADERS, strip=False).split('\0')
               if l.endswith(('.h', '.inc')) and '/tests/' not in l]
    key = digest_of(*tree_ids(site.repo, commit, BUNDLE_INPUTS), *headers,
                    *(f'{k}={v}' for k, v in sorted(site.section('bundle_env').items())))[:24]
    entry = site.cache / 'bundle' / key
    if not (entry / 'SOURCE_COMMIT.txt').is_file():
        say(f'GPU userland {key}: building')
        src = site.tree('bundle', commit)
        remove(entry)
        entry.mkdir(parents=True)
        layers = bundle_layers(site.repo, commit, site.section('bundle_env'))
        layer_env = {'PIANO_BUNDLE_LAYERS': str(site.cache / 'bundle-layers'),
                     'PIANO_LAYER_KEY_RUST': layers['rust'], 'PIANO_LAYER_KEY_MESA': layers['mesa'],
                     'PIANO_LAYER_KEY_SHADER': layers['shader'], 'PIANO_LAYER_KEY_DIRECT': layers['direct']}
        seconds = run_logged(['bash', 'tooling/pipeline/bundle.sh', entry], logs / 'bundle.log', src,
                             site.build_env(src, {**site.section('bundle_env', src=src), **layer_env}), 'GPU userland')
        say(f'GPU userland {key}: built in {seconds:.0f} s')
    return entry


KIT_KC = 'KC-s36p78-beta1'      # the names compose-step36p16.py reads a collection under
KIT_KERNEL = 'K-s36p78.macho'


def pack_collection(site, src, kernel, record, bundle, out, logs):
    """Check the linked collection of SRC and lay it out in OUT as compose-step36p16.py takes it."""
    sys.path[:0] = [str(src / 'tooling/kc'), str(src / 'tooling/persist')]
    import firmware
    from fileset_kc import Kernelcache, load_commands
    kc = src / 'out/k27/kc-k27-native.bin'
    env = site.build_env(src, site.section('collection_env', src=src), driver=True)
    for name, command in {
            'bootargs': ['tooling/k27/check-piano-bootargs-kc.py', kc, '--kc'],
            'gpu-abi': ['tooling/k27/check-gpu-abi-match.py', '--kc', kc, '--nam', next((bundle / 'pure-direct').glob('*.bundle'))],
            'kc-output': ['tooling/kc/check-kc-output.py', kc, *sorted((src / 'out/k27/kext').glob('*.json'))]}.items():
        run_logged(['python3', '-B', *command], logs / f'check-{name}.log', src, env, f'collection {name}')
    # Every feature set of the tree but the one of the abandoned native clock (k0161) must be in the collection.
    for pins in sorted((src / 'tooling/kc').glob('*-fileset-features.json')):
        if not pins.name.startswith('k0161'):
            run_logged(['python3', '-B', 'tooling/kc/check-fileset-features.py', kc, pins, '--natives', kc.with_suffix('.natives.json'), '--out',
                        src / f'out/{pins.stem}.evidence.json'], logs / f'check-{pins.stem}.log', src, env, f'collection {pins.stem}')
    data = kc.read_bytes()
    parsed = Kernelcache(data)

    def uuid_at(offset):
        return next(str(uuid.UUID(bytes=data[pos + 8:pos + 24])).upper() for cmd, pos, _ in load_commands(data, offset) if cmd == 0x1b)
    linked = uuid_at(parsed.entries['com.apple.kernel']['fileoff'])
    if linked != record['uuid']:
        raise Red(f"collection: it holds kernel {linked}, not {record['uuid']}")
    pins = firmware.pins_in(data)
    found, problems = firmware.staged(pins, src / 'out/firmware')
    if problems or len(found) != len(pins):
        raise Red('collection firmware: ' + '; '.join(f"{p['path']}: {why}" for p, why in problems))
    remove(out)
    for pin in pins:
        clone_file(src / 'out/firmware' / pin['path'], out / 'firmware' / pin['path'])
        (out / 'firmware' / pin['path']).chmod(0o600)
    (out / 'firmware').chmod(0o700)
    clone_file(kc, out / f'{KIT_KC}.bin')
    clone_file(kernel, out / KIT_KERNEL)
    commit, digest = commit_of(src, 'HEAD'), sha256(kc)
    natives = sorted(e for e in parsed.entries if e.startswith('com.unixnu.driver.'))
    write_json(out / f'{KIT_KC}-audit.json', {
        'result': 'PASS', 'mh_fileset': True, 'fileset_entries': len(parsed.entries), 'native_executable_ids': natives,
        'kernel_uuid': linked, 'kc_sha256': digest, 'kc_uuid': uuid_at(0), 'source_commit': commit,
        'firmware_pins': sorted(p['path'] for p in pins)})
    write_json(out / 'kc-provenance.json', {
        'release': 'Step 3.6.78', 'source_commit': commit, 'lane_mode': 'one-lane', 'lanes_built': ['beta1'],
        'recipe': 'tooling/pipeline/build', 'lanes': {'beta1': {
            'standalone_kernel': {'path': KIT_KERNEL, 'sha256': record['sha256'], 'uuid': linked},
            'kc': {'path': f'{KIT_KC}.bin', 'sha256': digest, 'bytes': len(data), 'uuid': uuid_at(0)},
            'audit': {'result': 'PASS', 'fileset_entries': len(parsed.entries),
                      'fileset_report': {'path': f'{KIT_KC}-audit.json', 'sha256': sha256(out / f'{KIT_KC}-audit.json')}}}}})
    # The private firmware settings of a unit's owner are never listed by digest.
    listed = sorted(p for p in out.iterdir() if p.is_file())
    (out / 'SHA256SUMS').write_text(''.join(f'{sha256(p)}  {p.name}\n' for p in listed))
    return {'sha256': digest, 'uuid': uuid_at(0), 'natives': len(natives), 'entries': len(parsed.entries)}


def ensure_collection(site, commit, bundle, logs):
    """(kept collection folder, kernel record) of COMMIT: linked again only when a driver input or the kernel changed."""
    src = site.tree('build', commit)
    kernel, record = ensure_kernel(site, src, commit, logs)
    paths = [p.rstrip('/') for p in KEXT_INPUTS]
    key = digest_of(*tree_ids(src, commit, paths), record['sha256'], *collection_inputs(site))[:24]
    entry = site.cache / 'collection' / key
    if not (entry / 'SHA256SUMS').is_file():
        seconds = lane(site, src, kernel, logs)
        check_native(site, src, logs)
        new = entry.with_name(key + '.new')
        result = pack_collection(site, src, kernel, record, bundle, new, logs)
        remove(entry)
        new.replace(entry)
        say(f"collection {key}: {result['natives']} native kexts, linked in {seconds:.0f} s")
    return entry, record


def collection_inputs(site):
    for name, value in sorted({**site.section('collection_env'), **site.section('inputs')}.items()):
        path = Path(value)
        yield f'{name} {sha256(path) if path.is_file() else value}'
