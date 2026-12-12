#!/usr/bin/env python3
"""Assemble the Direct Metal live overlay and additive static trust cache."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'tooling/userland'))
import stage

MERGE_91 = '644588670adc9442075a9bccb96f293c93631a33'
MERGE_101 = 'eeaf02f3946230b244ebed021d99953abd336f86'
MERGE_103 = '6c220853a9876dd2368625b7fb5406f579c507dc'
MERGE_114 = '361f1e291e917c65af2d6996384434b4dd7816b0'
MERGE_127 = '97834acb69374a231ea097ad97896ee6dff37e00'
MERGE_132 = '0be5a6ff0f9da1cda4847457d21780e01cf82d33'
DIRECT_SOURCE_23 = '32b5af0c79c131d81c51fe29b58b4b73cb4a6fb1'
BUNDLE = 'NativeAdrenoMetal.bundle'
GPU_UNIT = 'gpu-nativeadrenometal'
MACHOS = ('NativeAdrenoMetal', 'libpiano_a830_direct.dylib', 'libvulkan_freedreno.dylib')
EXPECTED = {
    'Contents/MacOS/NativeAdrenoMetal': 'a2ddc5b26148728f9a0474d9180e713960347f28d1417c09c35f17029db795ab',
    'Contents/MacOS/libpiano_a830_direct.dylib': 'a5f37de10f92776d642b4c38bdd89b1c5fb5123f4ce0ac19b54b1cf65e56c0ee',
    'Contents/MacOS/libvulkan_freedreno.dylib': 'ea1b5039313b010fe5024f139dd9ec1b47e2b822e106eaaa0688cc4ce1c07d87',
    'Contents/Resources/gpu_bvh.metallib': 'b7da88aae0b20968aec6da9a99e02b12d0f307c7b18a68e4d2eb1b9aeab3da97',
}
EXPECTED_BENCH = ('piano-direct-metal-compute', 'piano-metal-baseline', 'libpiano_a830_direct.dylib')
# The signed Unified and Pure Zero-Vulkan producers of each step, by release step.
UNIFIED_EXECUTABLES = {
    20: {
        'hybrid': '8443f389a4f1a27d450d75a37e471ab71a4362609aa8821cecb4f699351bc732',
        'pure-direct': 'e3fb989082643f7ac56565cfeb0e8231e5c51b83feabfa70881b337dede1a5af',
    },
    21: {
        'hybrid': '036140a18aa386e453878e0fa4d640d7fd18432666166cc0d1efc7d02ffdf3cd',
        'pure-direct': '1ed227c8c7937a7c7df71b59f70efabf36f94fc696df74e03429c3dc550124bc',
    },
    22: {
        'hybrid': '5d076124dd86c4b02f338a41e1c0770fdea84f00bdae6183bdc7b8635f2d9274',
        'pure-direct': '7dbd74afc339f764dcf465e84f7ac96eec87f6ede5643d548f4a86ea15e88e0c',
    },
}
# The signed Direct dylib that both bundles of a step carry, by release step. Step 3.6.22's producer stages it
# beside the bundles as well.
DIRECT_DYLIBS = {
    22: '9a96b48bf4ae02bb4043d207719d7ffa6c7afedcde5595509707e9ff825ff76b',
}
BENCH_DEST = '/usr/local/libexec/piano-direct-metal'
PURE_DEST = '/private/var/piano/direct-pure/NativeAdrenoMetal.bundle'


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def dump(path, obj):
    path.write_text(json.dumps(obj, indent=2, sort_keys=True) + '\n')


def hashes(name, data):
    if data[:4] == stage.MACHO:
        return {stage.macho_cdhash(data)}
    if data[:4] in stage.FAT_MAGICS:
        return set(stage.fat_cdhashes(name, data).values())
    return set()


def verify(path, *opts):
    subprocess.run(['/usr/bin/codesign', '--verify', '--strict', *opts, path], check=True)


def identity(path):
    verify(path)
    architecture = subprocess.check_output(['/usr/bin/lipo', '-archs', path], text=True).strip()
    signature = subprocess.run(['/usr/bin/codesign', '-dvvv', '--arch', architecture, path],
                               capture_output=True, text=True, check=True).stderr
    cdhash = next(line.partition('=')[2] for line in signature.splitlines() if line.startswith('CDHash='))
    assert hashes(path.name, path.read_bytes()) == {cdhash}, path
    return {'bytes': path.stat().st_size, 'sha256': digest(path), 'cdhash': cdhash,
            'architectures': [architecture]}


def file_row(unit, dest, inside, data):
    mode = '0755' if hashes(dest, data) else '0644'
    return dict(unit=unit, name=Path(dest).name, kind='file', on=True, mode=mode,
                owner='root:wheel', sha256=stage.sha(data), staged=f'files/{unit}/{inside}',
                dest=dest, label='-')


def verify_archive(live, tree, bundles):
    with tarfile.open(live / 'userland-update.tar') as archive:
        files = [member for member in archive if not member.isdir()]
        expected = {f'userland/{name}': data for name, (data, _) in tree.items()}
        assert len(files) == len(expected) and {member.name for member in files} == expected.keys()
        assert all(member.isfile() and archive.extractfile(member).read() == expected[member.name]
                   for member in files)
        for bundle, bundle_rows in bundles:
            for row in bundle_rows:
                original = bundle / row['dest'].split(f'/{BUNDLE}/', 1)[1]
                assert archive.extractfile('userland/' + row['staged']).read() == original.read_bytes()
    print(f'PASS {len(files)} files read back from the live archive')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('predecessor', 'bundle_stage', 'bench_stage', 'out'):
        parser.add_argument(name, type=Path)
    parser.add_argument('--step', type=int, choices=(16, 18, 19, 20, 21, 22, 23), default=16)
    parser.add_argument('--step18', type=Path, help='verified Step 3.6.18 predecessor kit for Step 3.6.19')
    parser.add_argument('--step19', type=Path, help='verified Step 3.6.19 predecessor kit for Step 3.6.20')
    parser.add_argument('--step20', type=Path, help='verified Step 3.6.20 predecessor kit for Step 3.6.21')
    parser.add_argument('--step21', type=Path, help='verified Step 3.6.21 predecessor kit for Step 3.6.22')
    parser.add_argument('--step22', type=Path, help='verified Step 3.6.22 predecessor kit for Step 3.6.23')
    args = parser.parse_args()
    for step, predecessor in ((19, args.step18), (20, args.step19), (21, args.step20), (22, args.step21),
                              (23, args.step22)):
        if (args.step == step) != (predecessor is not None):
            parser.error(f'--step{step - 1} is required only for Step 3.6.{step}')
    release = f's36p{args.step}'
    out = args.out.resolve()
    prior = args.predecessor / 'ul-s36p15/live'
    live = out / f'ul-{release}/live'
    live.mkdir(parents=True, exist_ok=True)
    old_record = json.loads((prior / 'live.json').read_text())
    assert digest(prior / 'userland-update.tar') == old_record['archive_sha256']
    rows, before = stage.read_staging(prior / 'staging')

    subprocess.run(['/usr/bin/shasum', '-a', '256', '-c', 'SHA256SUMS'],
                   cwd=args.bundle_stage, check=True)
    source = args.bundle_stage / ('hybrid' if args.step >= 19 else '') / BUNDLE
    if args.step == 16:
        for name, wanted in EXPECTED.items():
            assert digest(source / name) == wanted, name
    if args.step in UNIFIED_EXECUTABLES:
        for variant, wanted in UNIFIED_EXECUTABLES[args.step].items():
            path = args.bundle_stage / variant / BUNDLE / 'Contents/MacOS/NativeAdrenoMetal'
            assert digest(path) == wanted, path
    if args.step in DIRECT_DYLIBS:
        for variant in UNIFIED_EXECUTABLES[args.step]:
            path = args.bundle_stage / variant / BUNDLE / 'Contents/MacOS/libpiano_a830_direct.dylib'
            assert digest(path) == DIRECT_DYLIBS[args.step], path
    bundle = out / 'metal' / BUNDLE
    shutil.copytree(source, bundle, dirs_exist_ok=True)
    verify(bundle, '--deep')
    bundle_files = {path.relative_to(bundle).as_posix(): path for path in bundle.rglob('*') if path.is_file()}
    assert 'Contents/Info.plist' in bundle_files
    seal = 'Contents/_CodeSignature/CodeResources'
    base = f'{stage.GPU_APP_LIBRARY}/{stage.GPU_APP_DIR}/{BUNDLE}'
    seal_data = bundle_files[seal].read_bytes()
    gpu_rows = stage.gpu_app2_layer(GPU_UNIT, bundle.stem,
                                    [(name, path.read_bytes()) for name, path in bundle_files.items()
                                     if name != seal])
    gpu_rows.append((file_row(GPU_UNIT, f'{base}/{seal}', seal, seal_data), seal_data))
    subprocess.run([sys.executable, REPO / 'tooling/metal/check-bundle-paths.py',
                    bundle, '--checkout', REPO], check=True)
    macho_names = (*MACHOS, 'nam-gl-compiler') if args.step >= 20 else MACHOS
    macho = {name: identity(bundle / 'Contents/MacOS' / name) for name in macho_names}
    assert all(macho[name]['architectures'] == ['arm64e'] for name in MACHOS)
    linkage = subprocess.check_output(['/usr/bin/otool', '-L', bundle / 'Contents/MacOS/NativeAdrenoMetal'],
                                      text=True)
    assert any(line.strip().startswith('@loader_path/libpiano_a830_direct.dylib (')
               for line in linkage.splitlines())
    print('PASS bundle arm64e signatures, paths and local Direct Metal dependency')
    bundles = [(bundle, [row for row, _ in gpu_rows if row['dest'].startswith(base + '/')])]
    pure_rows = []
    pure_provenance = {}
    if args.step >= 19:
        pure = out / 'metal/pure-direct' / BUNDLE
        shutil.copytree(args.bundle_stage / 'pure-direct' / BUNDLE, pure, dirs_exist_ok=True)
        verify(pure, '--deep')
        subprocess.run([sys.executable, REPO / 'tooling/metal/check-bundle-paths.py',
                        pure, '--checkout', REPO], check=True)
        pure_files = {path.relative_to(pure).as_posix(): path for path in pure.rglob('*') if path.is_file()}
        assert not any(Path(name).name == 'libvulkan_freedreno.dylib' for name in pure_files)
        pure_machos = {}
        for name, path in sorted(pure_files.items()):
            data = path.read_bytes()
            pure_rows.append((file_row('piano-direct-pure', f'{PURE_DEST}/{name}', name, data), data))
            if hashes(name, data):
                pure_machos[name] = identity(path)
        assert all(entry['architectures'] == ['arm64e'] for entry in pure_machos.values())
        assert {f'Contents/MacOS/{name}' for name in MACHOS[:2]} <= pure_machos.keys()
        pure_provenance = {'destination': PURE_DEST, 'mach_o': pure_machos,
                           'bundle_files': {name: digest(path) for name, path in pure_files.items()}}
        bundles.append((pure, [row for row, _ in pure_rows]))

    bench = args.bench_stage
    if args.step == 16:
        bench = out / 'tools/direct-a830'
        bench.mkdir(parents=True, exist_ok=True)
    bench_names = EXPECTED_BENCH
    if args.step >= 23:
        # The standalone and both plugin routes share the same build and
        # GPU BVH pass ABI. Do not silently carry an older benchmark kit.
        if (bench / 'SHA256SUMS').is_file():
            subprocess.run(['/usr/bin/shasum', '-a', '256', '-c', 'SHA256SUMS'], cwd=bench, check=True)
        for name in ('Contents/MacOS/libpiano_a830_direct.dylib', 'Contents/Resources/gpu_bvh.metallib'):
            assert digest(bench / Path(name).name) == digest(bundle / name) == digest(pure / name), name
        if (bench / 'piano-direct-metal-rt').is_file():
            bench_names += ('piano-direct-metal-rt',)
    benchmark_files = sorted(set(args.bench_stage.glob('*.metallib')) |
                             {args.bench_stage / name for name in bench_names})
    bench_rows = []
    for path in benchmark_files:
        target = Path(shutil.copy2(path, bench / path.name)) if args.step == 16 else path
        assert digest(path) == digest(target)
        data = target.read_bytes()
        bench_rows.append((file_row('piano-direct-metal', f'{BENCH_DEST}/{path.name}', path.name, data), data))
    standalone = {name: identity(bench / name) for name in bench_names}
    assert all(entry['architectures'] == ['arm64e'] for entry in standalone.values())
    tools = args.predecessor / 'tools'
    probe = prior / 'staging/files/vtenc-probe/vtenc-probe'
    if args.step == 16:
        tools = out / 'tools'
        for name in ('fastrpc-probe', 'libcdsprpc.dylib', 'libcalculator_skel.so'):
            shutil.copy2(args.predecessor / 'tools' / name, tools / name)
        probe = tools / 'vtenc-probe'
    fastrpc = {name: identity(tools / name) for name in ('fastrpc-probe', 'libcdsprpc.dylib')}
    vtenc = identity(probe)
    probe_data = probe.read_bytes()
    dest = '/usr/local/bin/vtenc-probe'

    carried = []
    for unit, kind, on, mode, owner, group, checksum, staged, target, label in rows:
        if target.startswith((base + '/', f'{stage.GPU_ADDONS}/{BUNDLE}/')):
            continue
        data = before[staged]
        if target == dest:
            data, checksum = probe_data, vtenc['sha256']
        carried.append((dict(unit=unit, kind=kind, on=on == '1', mode=mode, owner=f'{owner}:{group}',
                             sha256=checksum, staged=staged, dest=target, label=label), data))
    items = [*carried, *gpu_rows, *pure_rows, *bench_rows]
    tree = stage.staging_tree({}, items)
    stage.sync_tree(live / 'staging', tree)
    installed_rows, installed_files = stage.read_staging(live / 'staging')
    assert len(installed_rows) == len(items)
    archive = stage.deterministic_tar(tree, 'userland')
    (live / 'userland-update.tar').write_bytes(archive)
    verify_archive(live, tree, bundles)
    apply = live / 'apply-update.sh'
    apply.write_text(stage.APPLY.format(staging=old_record['staging'], tar_sha=stage.sha(archive)))
    apply.chmod(0o755)
    if args.step == 16:
        shutil.copytree(prior / 'qualification', live / 'qualification', dirs_exist_ok=True)

    prior_cache = (prior / 'kernel.macho.trustcache').read_bytes()
    assert prior_cache == (args.predecessor / 'K-s36p15.macho.trustcache').read_bytes()
    trust_base = 'Step 3.6.15'
    trust_predecessor = args.step18 or args.step19 or args.step20 or args.step21 or args.step22
    if trust_predecessor:
        trust_step = args.step - 1
        trust_base = f'Step 3.6.{trust_step}'
        trust_live = trust_predecessor / f'ul-s36p{trust_step}/live'
        trust_file = trust_predecessor / f'K-s36p{trust_step}.macho.trustcache'
        trust_record = json.loads((trust_live / 'live.json').read_text())
        assert digest(trust_file) == digest(trust_live / 'kernel.macho.trustcache') == trust_record['trust']['sha256']
        cache = trust_file.read_bytes()
        assert stage.common.trust_hashes(prior_cache) <= stage.common.trust_hashes(cache)
        prior_cache = cache
    prior_hashes = stage.common.trust_hashes(prior_cache)
    overlay = set().union(*(hashes(name, data) for name, data in installed_files.items()))
    wanted = overlay | {entry['cdhash'] for entry in fastrpc.values()}
    trust, added = stage.add_trust(prior_cache, wanted, rekey_release=True)
    installed = stage.common.trust_hashes(trust)
    assert installed == prior_hashes | {bytes.fromhex(cdhash) for cdhash in wanted}
    untrusted = sorted(cdhash for cdhash in overlay if bytes.fromhex(cdhash) not in installed)
    assert not untrusted
    for path in (live / 'kernel.macho.trustcache', out / f'K-{release}.macho.trustcache'):
        path.write_bytes(trust)

    old_files = {entry['dest']: entry for entry in old_record['files']}
    files = []
    for row, data in items:
        cdhashes = sorted(hashes(row['dest'], data))
        previous = old_files.get(row['dest'], {})
        files.append({**previous, **row, 'cdhash': cdhashes[0] if len(cdhashes) == 1 else None,
                      **({'slice_cdhashes': stage.fat_cdhashes(row['dest'], data)}
                         if data[:4] in stage.FAT_MAGICS else {})})
    patches = sorted((REPO / 'tooling/metal/turnip-a830/mesa').glob('*.patch'))
    provenance = {'merge': {16: MERGE_91, 18: MERGE_101, 19: MERGE_103, 20: MERGE_114,
                            21: MERGE_127, 22: MERGE_132, 23: DIRECT_SOURCE_23}[args.step],
                  'bundle_files': {name: digest(path) for name, path in bundle_files.items()},
                  'mach_o': macho, 'turnip': {'patches': {path.name: digest(path) for path in patches}}}
    if args.step >= 19:
        metal = REPO / 'tooling/metal'
        air_patches = (
            metal / 'translator-rebase/fork/0010-translator-Ignore-undeclared-function-constant-values.patch',
            metal / 'nam-ssbo-range/source/bridge-inputs/patches/air-generic-private-pointers-installed.patch',
        )
        provenance.update(pure_direct=pure_provenance,
                          air_patches={path.name: digest(path) for path in air_patches})
        if args.step >= 22:
            # The Step 3.6.22 producer staged the two signed bundles and the Direct dylib they both carry, and no
            # bridge archive: the provenance names that dylib where the earlier steps named the archive.
            staged_direct = args.bundle_stage / 'libpiano_a830_direct.dylib'
            assert not (args.bundle_stage / 'bridge-direct.a').exists()
            assert digest(staged_direct) == macho['libpiano_a830_direct.dylib']['sha256']
            provenance.update(link_bridge_sha256=None, staged_direct_dylib_sha256=digest(staged_direct))
        else:
            provenance['link_bridge_sha256'] = digest(args.bundle_stage / 'bridge-direct.a')
    if args.step == 16 or args.step >= 19:
        dump(out / 'metal-provenance.json', provenance)
    dump(live / 'live.json', {**old_record, 'files': files, 'archive_sha256': stage.sha(archive),
                             'metal': provenance, 'direct_a830': standalone, 'vtenc_probe': vtenc,
                             'fastrpc_host_tools': fastrpc, 'installed_trust': trust_base,
                             'installed_trust_sha256': stage.sha(prior_cache),
                             'desktop_manifest_sha256': stage.sha(tree['manifest.tsv'][0]),
                             'predecessor': {'archive_sha256': old_record['archive_sha256'],
                                             'stage_sums_sha256': digest(prior / 'staging/SHA256SUMS')},
                             'stage_delta': {'gpu_bundle': BUNDLE, 'standalone_directory': BENCH_DEST,
                                             'rebuilt': dest},
                             'untrusted': untrusted, 'untrusted_as_installed': len(untrusted),
                             'trust': {'path': 'kernel.macho.trustcache', 'sha256': stage.sha(trust),
                                       'predecessor_count': len(prior_hashes), 'count': len(installed),
                                       'overlay_count': len(overlay), 'added_cdhashes': added}})
    print(f'PASS {len(installed_rows)} install rows, {len(overlay)} overlay CDHashes, '
          f'{len(prior_hashes)} retained + {len(added)} added, untrusted_as_installed == {len(untrusted)}')


if __name__ == '__main__':
    main()
