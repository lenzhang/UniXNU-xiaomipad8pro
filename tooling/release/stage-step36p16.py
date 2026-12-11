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
BENCH_DEST = '/usr/local/libexec/piano-direct-metal'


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


def verify_archive(live, tree, bundle, bundle_rows):
    with tarfile.open(live / 'userland-update.tar') as archive:
        files = [member for member in archive if not member.isdir()]
        expected = {f'userland/{name}': data for name, (data, _) in tree.items()}
        assert len(files) == len(expected) and {member.name for member in files} == expected.keys()
        assert all(member.isfile() and archive.extractfile(member).read() == expected[member.name]
                   for member in files)
        for row in bundle_rows:
            original = bundle / row['dest'].split(f'/{BUNDLE}/', 1)[1]
            assert archive.extractfile('userland/' + row['staged']).read() == original.read_bytes()
    print(f'PASS {len(files)} files read back from the live archive')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('predecessor', 'bundle_stage', 'bench_stage', 'out'):
        parser.add_argument(name, type=Path)
    parser.add_argument('--step', type=int, choices=(16, 18), default=16)
    args = parser.parse_args()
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
    source = args.bundle_stage / BUNDLE
    if args.step == 16:
        for name, wanted in EXPECTED.items():
            assert digest(source / name) == wanted, name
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
    macho = {name: identity(bundle / 'Contents/MacOS' / name) for name in MACHOS}
    assert all(entry['architectures'] == ['arm64e'] for entry in macho.values())
    linkage = subprocess.check_output(['/usr/bin/otool', '-L', bundle / 'Contents/MacOS/NativeAdrenoMetal'],
                                      text=True)
    assert any(line.strip().startswith('@loader_path/libpiano_a830_direct.dylib (')
               for line in linkage.splitlines())
    print('PASS bundle arm64e signatures, paths and local Direct Metal dependency')

    bench = args.bench_stage
    if args.step == 16:
        bench = out / 'tools/direct-a830'
        bench.mkdir(parents=True, exist_ok=True)
    benchmark_files = sorted(set(args.bench_stage.glob('*.metallib')) |
                             {args.bench_stage / name for name in EXPECTED_BENCH})
    bench_rows = []
    for path in benchmark_files:
        target = Path(shutil.copy2(path, bench / path.name)) if args.step == 16 else path
        assert digest(path) == digest(target)
        data = target.read_bytes()
        bench_rows.append((file_row('piano-direct-metal', f'{BENCH_DEST}/{path.name}', path.name, data), data))
    standalone = {name: identity(bench / name) for name in EXPECTED_BENCH}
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
    items = [*carried, *gpu_rows, *bench_rows]
    tree = stage.staging_tree({}, items)
    stage.sync_tree(live / 'staging', tree)
    installed_rows, installed_files = stage.read_staging(live / 'staging')
    assert len(installed_rows) == len(items)
    archive = stage.deterministic_tar(tree, 'userland')
    (live / 'userland-update.tar').write_bytes(archive)
    verify_archive(live, tree, bundle, [row for row, _ in gpu_rows if row['dest'].startswith(base + '/')])
    apply = live / 'apply-update.sh'
    apply.write_text(stage.APPLY.format(staging=old_record['staging'], tar_sha=stage.sha(archive)))
    apply.chmod(0o755)
    if args.step == 16:
        shutil.copytree(prior / 'qualification', live / 'qualification', dirs_exist_ok=True)

    prior_cache = (prior / 'kernel.macho.trustcache').read_bytes()
    assert prior_cache == (args.predecessor / 'K-s36p15.macho.trustcache').read_bytes()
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
    provenance = {'merge': MERGE_91 if args.step == 16 else MERGE_101,
                  'bundle_files': {name: digest(path) for name, path in bundle_files.items()},
                  'mach_o': macho, 'turnip': {'patches': {path.name: digest(path) for path in patches}}}
    if args.step == 16:
        dump(out / 'metal-provenance.json', provenance)
    dump(live / 'live.json', {**old_record, 'files': files, 'archive_sha256': stage.sha(archive),
                             'metal': provenance, 'direct_a830': standalone, 'vtenc_probe': vtenc,
                             'fastrpc_host_tools': fastrpc, 'installed_trust': 'Step 3.6.15',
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
