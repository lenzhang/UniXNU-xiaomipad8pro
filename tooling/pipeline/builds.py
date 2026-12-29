# SPDX-License-Identifier: GPL-2.0-or-later
"""The build steps `land` and `build` share: the kernel and the kext objects, both from a cache under their inputs."""
import json
import os
import re
import shutil
import subprocess
import sys
import time
import uuid
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from pipelib import Red, clean_env, clone_file, commit_of, digest_of, git, remove, run_logged, say, sha256, tree_ids, write_json

KERNEL_INPUTS = ('patches/k27', 'patches/k273', 'patches/armcpu', 'tooling/kernel', 'tooling/kc/kc_layout.py', 'tooling/repro')
# The kext builders run in dependency-respecting waves: the prerequisite stubs and family kexts first, then the kexts whose
# declared inputs ran in an earlier wave (independent kexts share a wave, through ThreadPoolExecutor). A comment in a builder or a
# descriptor names the dependency; these are the build-time reads of out/ between builders.
KEXT_PREREQUISITES = ('ARMPlatformStandIn', 'IOSkywalkFamily', 'IO80211Family')
KEXT_DEPENDS = {
    'NativeGopDisplay': ('PianoDpu',),      # reads and regenerates out/native-kexts/PianoDpu/gen/PanelTables.h
    'PianoDwc3': ('ARMPlatformStandIn', 'PianoA830', 'NativeGopDisplay'),   # reads their objects for its extra-vtable link
}
CODELESS_KEXTS = ('PianoUsbHostStack', 'PianoUsbHostStackA2')
_UNSET = object()
BUNDLE_INPUTS = ('tooling/metal', 'tooling/pipeline/bundle.sh', 'package/PianoA830/kits', 'package/NativeSoftMetal', 'package/include',
                 'tooling/k27/plugin-name.py', 'tooling/k27/check-gpu-abi-match.py', 'tooling/k27/probe.sh',
                 'tooling/kernel/build-kernel.py')
BUNDLE_HEADERS = ('package/PianoA830', 'package/NativeGopDisplay')      # it reads the drivers' headers, not their code
KEXT_INPUTS = ('package/', 'tooling/k27/', 'tooling/kc/', 'configs/k27-native-kexts.txt', 'data/', 'firmware/', *KERNEL_INPUTS)


def selected_build_inputs(site=None, repo=None):
    """The selected macOS build's pins document and base collection, by content digest, for the kernel and kext
    stamps: switching builds (or changing either file at the same path) stales both."""
    root = Path(repo or (site.repo if site is not None else '.'))
    env = clean_env()
    if site is not None:
        env.update({k: str(v) for k, v in site.section('env').items()})
        env.update({k: str(v) for k, v in site.section('kernel_env').items()})
        env.update({k: str(v) for k, v in site.section('collection_env').items()})
    pins = env.get('K273_PINS')
    pin_path = Path(pins) if pins else root / 'tooling/repro/pins.json'
    if not pin_path.is_absolute():
        pin_path = root / pin_path
    yield f'pins {sha256(pin_path) if pin_path.is_file() else "missing"}'
    seen = set()
    for name in ('K273_KC', 'KC_BASE'):
        value = env.get(name)
        if not value:
            continue
        path = Path(value)
        if not path.is_absolute():
            path = root / path
        identity = str(path.resolve()) if path.exists() else str(path)
        if identity in seen:
            continue
        seen.add(identity)
        yield f'kc {sha256(path) if path.is_file() else value}'


def kernel_key(repo, commit, site=None):
    return digest_of(*tree_ids(repo, commit, KERNEL_INPUTS), *selected_build_inputs(site, repo=repo))[:24]


def collection_key(src, commit, record, site):
    """The collection's key: every kext input (the feature-gate manifests included: they are checked against the linked KC),
    the kernel's digest and the site's collection inputs."""
    paths = [p.rstrip('/') for p in KEXT_INPUTS]
    return digest_of(*tree_ids(src, commit, paths), record['sha256'], *collection_inputs(site))[:24]


def ensure_kernel(site, src, commit, logs):
    """(kernel, its record) for COMMIT, checked out in SRC. Built only when no kept kernel has these inputs; the build
    root persists so build-kernel.py keeps its staged XNU and object tree and only recompiles what a patch changed."""
    key = kernel_key(src, commit, site)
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


def kext_jobs(env):
    """How many kext builders run at once: PIANO_KEXT_JOBS, else min(CPUs, 16)."""
    value = env.get('PIANO_KEXT_JOBS')
    if value is None:
        value = os.environ.get('PIANO_KEXT_JOBS', '')
    text = str(value).strip()
    if not text:
        return min(os.cpu_count() or 8, 16)
    try:
        jobs = int(text)
    except ValueError:
        jobs = 0
    if jobs < 1:
        raise Red(f'PIANO_KEXT_JOBS={text}: not a positive integer')
    return jobs


def _usbstack(names, env):
    """The list block of tooling/k27/build-native-image.sh (PIANO_KEXT_PROFILE / PIANO_USBHOST_A2 / PIANO_USBHOST_STACK):
    the names it builds and the variables it exports to the builders."""
    exports = {}
    profile = env.get('PIANO_KEXT_PROFILE', '')
    drop = env.get('PIANO_USBHOST_STACK_DROP', _UNSET)
    a2 = env.get('PIANO_USBHOST_A2')
    if profile == 'usbhost-a2':
        a2, drop = '1', ''
        exports['PIANO_USBHOST_A2'] = '1'
        if 'PIANO_USBHOST_STACK_DROP' in env:
            exports['PIANO_USBHOST_STACK_DROP'] = ''
    elif profile:
        raise Red(f'PIANO_KEXT_PROFILE={profile}: unknown (usbhost-a2, or unset)')
    effective_a2 = '1' if a2 is None else a2
    stack = '1' if effective_a2 == '1' else env.get('PIANO_USBHOST_STACK', '0')
    if stack != '1':
        return list(names), exports
    exports['PIANO_USBHOST_STACK'] = '1'
    if drop is _UNSET:
        default = 'PianoTouch'
        if env.get('KC_NATIVE_PLACEMENT', 'best-fit') == 'best-fit':
            builder = str(env.get('KC_BUILDER', ''))
            if not builder:
                default = ''
            else:
                try:
                    has = 'KC_NATIVE_PLACEMENT' in Path(builder).read_text(errors='replace')
                except OSError:
                    has = False
                if has:
                    default = ''
        drop = default
    dropped = set(str(drop).split())
    kept = [n for n in names if n not in dropped]
    if effective_a2 == '1':
        return kept + ['PianoUsbHostStackA2', 'PianoXhciHost'], exports
    return kept + ['PianoUsbHostStack'], exports


def kext_builders(src, env):
    """([(kext, builder)] in the kext list's order, extra env exports) of the kexts tooling/k27/build-native-image.sh builds."""
    text = (src / 'tooling/k27/build-native-image.sh').read_text()
    names = []
    for line in (src / 'configs/k27-native-kexts.txt').read_text().splitlines():
        fields = line.split('#', 1)[0].split()
        if fields:
            names.append(fields[0])
    exports = {}
    if 'PIANO_USBHOST_A2' in text:         # the real script's list block; a stand-in test script has none
        names, exports = _usbstack(names, env)
    scripts = dict(re.findall(r'\b(\w+)\) b=([\w-]+)', text))
    pairs = []
    for name in names:
        if name in CODELESS_KEXTS:
            continue
        if name not in scripts:
            raise Red(f'kexts: no build script for {name}')
        pairs.append((name, scripts[name]))
    return pairs, exports


def kext_waves(pairs):
    """Waves of (kext, builder): the prerequisite kexts first, then each wave the kexts whose prerequisites ran in an earlier
    wave; independent kexts share a wave. Every wave keeps the kext list's order."""
    by_name = dict(pairs)
    order = [name for name, _ in pairs]
    known = set(order)
    waves, done = [], set()
    first = [name for name in KEXT_PREREQUISITES if name in known]
    if first:
        waves.append(first)
        done.update(first)
    remaining = [name for name in order if name not in done]
    while remaining:
        wave = [name for name in remaining if all(d in done or d not in known for d in KEXT_DEPENDS.get(name, ()))]
        if not wave:        # a cycle: keep the list's order deterministic and break it
            wave = [remaining[0]]
        waves.append(wave)
        done.update(wave)
        remaining = [name for name in remaining if name not in wave]
    return [[(name, by_name[name]) for name in wave] for wave in waves]


def kext_environment(src, env, exports):
    """The environment the builders and build-native-image.sh's own kext loop see at each cache lookup: the header's k27
    SDK and KC exports plus the USB-stack exports, so their cache keys agree. A stand-in test repository has no SDK scripts."""
    resolved = dict(env)
    scripts = ('tooling/k27/k27-sdk-env.sh', 'tooling/k27/probe.sh', 'tooling/kc/kc-inputs.sh')
    if all((src / path).is_file() for path in scripts):
        snippet = ('set -euo pipefail; set -f\n'
                   'D=$PWD\n'
                   '. tooling/k27/k27-sdk-env.sh\n'
                   '. tooling/k27/probe.sh\n'
                   '. tooling/kc/kc-inputs.sh\n'
                   'kc_select_line\n'
                   'if [ -n "${K27_RECIPE_DIR:-}" ]; then\n'
                   '  : "${K27_KERNEL:?set the standalone linked kernel path}"\n'
                   '  kc_resolve_base "$D"\n'
                   '  if [ "$KC_LINE" = k273 ]; then\n'
                   '    : "${IOMFB_ABI_REFERENCE_KC:?set the pinned vma2 KC for GOP ABI generation}"\n'
                   '    python3 tooling/repro/k27-inputs.py kc k27 "$IOMFB_ABI_REFERENCE_KC"\n'
                   '  fi\n'
                   'elif [ "$KC_LINE" = k273 ]; then\n'
                   '  kc_resolve_base "$D"\n'
                   'fi\n'
                   'mkdir -p out/k27\n'
                   'exec env -0\n')
        done = subprocess.run(['bash', '-c', snippet], cwd=src, env=clean_env(resolved), capture_output=True)
        if done.returncode:
            why = done.stderr.decode(errors='replace').strip()[-300:] or f'bash exit {done.returncode}'
            raise Red(f'kexts: environment: {why}')
        resolved = dict(item.split('=', 1) for item in done.stdout.decode().split('\0') if '=' in item)
    resolved.update(exports)
    return resolved


def _last_line(text):
    lines = [line for line in text.strip().splitlines() if line.strip()]
    return lines[-1].strip()[:200] if lines else ''


def _tail_reason(log):
    lines = [line for line in Path(log).read_text(errors='replace').splitlines() if line.strip()]
    why = next((l for l in reversed(lines) if re.search(r'\bFAIL|[Ee]rror|assert|not |no ', l)), lines[-1] if lines else '')
    return why.strip()[:200]


def build_kexts(src, env, logs):
    """Build the kexts in dependency-respecting waves (independent builders concurrently, through the kext cache), failing
    before later waves when a wave has a failure, then report every kext in the list's order."""
    logs = Path(logs)
    pairs, exports = kext_builders(src, env)
    if not pairs:
        return
    builder_env = kext_environment(src, env, exports)
    jobs = kext_jobs(builder_env)
    cache = builder_env.get('PIANO_KEXT_CACHE', '')
    out = src / 'out/k27'
    out.mkdir(parents=True, exist_ok=True)
    results = {}

    def run_one(pair):
        name, builder = pair
        info = {'name': name, 'builder': builder}
        begin = time.time()
        try:
            if cache:
                got = subprocess.run([sys.executable, '-B', 'tooling/pipeline/kext-cache.py', 'get', name, builder], cwd=src,
                                     env=builder_env, capture_output=True, text=True, stdin=subprocess.DEVNULL)
                if got.returncode == 0:
                    info.update(status='cache', seconds=time.time() - begin)
                    return info
                if got.returncode != 1:
                    info.update(status='failed', code=got.returncode, reason=_last_line(got.stderr or got.stdout) or 'kext-cache get')
                    return info
            log = out / f'build-native-{builder}.log'
            with open(log, 'w') as stream:
                code = subprocess.run(['nice', '-n', '19', 'bash', f'tooling/k27/build-native-{builder}.sh'], cwd=src, env=builder_env,
                                      stdin=subprocess.DEVNULL, stdout=stream, stderr=subprocess.STDOUT).returncode
            if code:
                info.update(status='failed', code=code, reason=_tail_reason(log), seconds=time.time() - begin)
                return info
            if cache:
                put = subprocess.run([sys.executable, '-B', 'tooling/pipeline/kext-cache.py', 'put', name, builder], cwd=src,
                                     env=builder_env, capture_output=True, text=True, stdin=subprocess.DEVNULL)
                if put.returncode:
                    info.update(status='failed', code=put.returncode, reason=_last_line(put.stderr or put.stdout) or 'kext-cache put')
                    return info
            info.update(status='built', seconds=time.time() - begin)
        except OSError as error:
            info.update(status='failed', code=1, reason=str(error)[:200])
        return info

    log = logs / 'kext-builders.log'
    log.parent.mkdir(parents=True, exist_ok=True)
    failed = []
    with open(log, 'w') as stream:
        for index, wave in enumerate(kext_waves(pairs), 1):
            stream.write('wave %d: %s\n' % (index, ' '.join(name for name, _ in wave)))
            stream.flush()
            if jobs <= 1 or len(wave) == 1:
                done = [run_one(pair) for pair in wave]
            else:
                with ThreadPoolExecutor(max_workers=min(jobs, len(wave))) as pool:
                    done = list(pool.map(run_one, wave))
            for info in done:
                results[info['name']] = info
            if any(info['status'] == 'failed' for info in done):
                failed = [results[name] for name, _ in pairs if name in results and results[name]['status'] == 'failed']
                break
        stream.write('summary:\n')
        for name, builder in pairs:
            info = results.get(name)
            if info is None:
                stream.write(f'  {name} ({builder}): not run\n')
            elif info['status'] == 'cache':
                stream.write(f'  {name} ({builder}): from cache in {info["seconds"]:.1f} s\n')
            elif info['status'] == 'built':
                stream.write(f'  {name} ({builder}): built in {info["seconds"]:.1f} s\n')
            else:
                stream.write(f'  {name} ({builder}): exit {info.get("code", 1)}: {info.get("reason", "")}\n')
    if failed:
        why = '; '.join(f"{info['name']}: {info.get('reason', '')}" for info in failed)
        (logs / 'kexts.log').write_text(log.read_text())
        raise Red(f"kexts: exit {failed[0].get('code', 1)}: {why} (log {logs / 'kexts.log'})")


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
    start = time.time()
    build_kexts(src, env, logs)
    run_logged(['bash', 'tooling/k27/build-native-image.sh'], logs / 'kexts.log', src, env, 'kexts')
    return time.time() - start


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
    key = collection_key(src, commit, record, site)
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
    yield from selected_build_inputs(site)
