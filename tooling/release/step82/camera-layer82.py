#!/usr/bin/env python3
"""Replace Step 82's nine camera rows from a verified B-TC package (int82 12-20: copy of camera-layer81.py).

Step 82 (like 79, 80 and 81) carries the signed Step 78 package byte-identically (no re-sign): its source_commit is the Step 78 tip, so the
TIP gate is "the camera sources at the package's commit and at TIP are identical" (git diff of tooling/camera), not
source_commit == TIP. The package is copied into the kit as camera-s36p82.

Default is dry: validate and compute all deltas without writing. --apply also
regenerates the live archive, trust cache and records; it never touches a tablet.
"""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tarfile

UNIT = 'piano-camera-apps'
APPS = ('PianoCamera.app', 'PianoCameraCapture.app')
EXT = 'com.unixnu.PianoCamera.Extension'
HOST = 'com.unixnu.PianoCamera'
CAPTURE = HOST + 'Capture'


def load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def sha_bytes(data):
    return hashlib.sha256(data).hexdigest()


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def macho_hashes(stage, dest, data):
    if data[:4] == stage.MACHO:
        return {stage.macho_cdhash(data)}
    if data[:4] in stage.FAT_MAGICS:
        return set(stage.fat_cdhashes(dest, data).values())
    return set()


def replace(path, data, mode=None):
    temp = path.with_name(path.name + '.new')
    temp.write_bytes(data)
    if mode is not None:
        temp.chmod(mode)
    os.replace(temp, path)


def main():
    home = Path.home()
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tip')
    parser.add_argument('--source-repo', type=Path, default=home / 'Downloads/XiaomiPad8Pro-Ubuntu/UniXNU-piano')
    parser.add_argument('--repo', type=Path, default=home / 'scratch/wt-s36p55')
    parser.add_argument('--kit', type=Path, required=True)
    parser.add_argument('--package', type=Path, required=True)
    parser.add_argument('--source-tree', type=Path, default=home / 'scratch/wt-nam-s37')
    parser.add_argument('--apply', action='store_true')
    args = parser.parse_args()
    source = args.source_repo.resolve()
    # Content gate (merge or cherry-pick), not SHA ancestry.
    tip = load(Path(__file__).resolve().parent.parent / 'step79' / 'tipcheck79.py', 'tipcheck79').check(source, args.tip, video=False)
    repo = args.repo.resolve()
    kit = args.kit.resolve()
    package = args.package.resolve()
    live = kit / 'ul-s36p82/live'
    stage = load(repo / 'tooling/userland/stage.py', 'stage82')
    if subprocess.check_output(['git', '-C', args.source_tree, 'rev-parse', 'HEAD'], text=True).strip() != tip:
        raise SystemExit('--source-tree must be the clean TIP producer worktree')
    # package-camera.py --verify pins source_commit to the tree's HEAD; the carried package names the Step 78 tip, so verify the
    # signatures, entitlements and bundles with its verify_package() and compare the executables, then gate the source below.
    signed = json.loads((package / 'cdhashes.json').read_text())
    packager = load(args.source_tree / 'tooling/camera/extension/package-camera.py', 'packagecamera82')
    if packager.verify_package(package) != signed['executables']:
        raise SystemExit('signed executables differ from the package cdhashes.json')
    if signed['source_commit'] != tip and subprocess.run(
            ['git', '-C', str(source), 'diff', '--quiet', signed['source_commit'], tip, '--', 'tooling/camera']).returncode != 0:
        raise SystemExit('camera sources differ between the package commit and TIP: rebuild and re-sign the package')
    expected = {entry['path']: entry for entry in signed['executables']}
    if {entry['identifier'] for entry in signed['executables']} != {EXT, HOST, CAPTURE}:
        raise SystemExit('camera package does not contain exactly host, extension and Capture')
    record = json.loads((live / 'live.json').read_text())
    rows, before = stage.read_staging(live / 'staging')
    old_camera = [row for row in rows if row[0] == UNIT]
    if len(old_camera) != 9:
        raise SystemExit(f'expected nine camera rows, found {len(old_camera)}')
    old_dests = {row[8] for row in old_camera}
    payloads = {}
    for app in APPS:
        for path in sorted((package / app).rglob('*')):
            if path.is_symlink() or (not path.is_file() and not path.is_dir()):
                raise SystemExit(f'unsupported camera package entry: {path}')
            if path.is_file():
                inside = path.relative_to(package).as_posix()
                payloads['/Applications/' + inside] = path.read_bytes()
    if set(payloads) != old_dests:
        raise SystemExit('signed package files differ from the nine carried camera rows')
    for inside, entry in expected.items():
        dest = '/Applications/' + inside
        data = payloads[dest]
        if sha_bytes(data) != entry['sha256'] or macho_hashes(stage, dest, data) != {entry['cdhash']}:
            raise SystemExit(f'{dest}: bytes or CDHash differ from cdhashes.json')
    items = []
    for row in rows:
        unit, kind, on, mode, owner, group, checksum, staged, dest, label = row
        data = payloads[dest] if unit == UNIT else before[staged]
        items.append((dict(unit=unit, kind=kind, on=on == '1', mode=mode, owner=f'{owner}:{group}',
                           sha256=sha_bytes(data), staged=staged, dest=dest, label=label), data))
    tree = stage.staging_tree({}, items)
    archive = stage.deterministic_tar(tree, 'userland')
    old_files = {entry['dest']: entry for entry in record['files']}
    old_hashes = {dest: set().union(macho_hashes(stage, dest, before[row[7]]))
                  for row in rows for dest in [row[8]] if row[0] == UNIT}
    new_hashes = {dest: macho_hashes(stage, dest, data) for dest, data in payloads.items()}
    ext_dest = next('/Applications/' + e['path'] for e in signed['executables'] if e['identifier'] == EXT)
    host_dest = next('/Applications/' + e['path'] for e in signed['executables'] if e['identifier'] == HOST)
    capture_dest = next('/Applications/' + e['path'] for e in signed['executables'] if e['identifier'] == CAPTURE)
    if old_hashes[ext_dest] == new_hashes[ext_dest] or old_hashes[host_dest] == new_hashes[host_dest]:
        raise SystemExit('extension and enclosing host CDHashes must both change')
    prior_trust = (live / 'kernel.macho.trustcache').read_bytes()
    prior_hashes = stage.common.trust_hashes(prior_trust)
    wanted = set(new_hashes[ext_dest]) | set(new_hashes[host_dest])
    capture_old = next(iter(old_hashes[capture_dest]), None)
    capture_trusted = capture_old is not None and bytes.fromhex(capture_old) in prior_hashes
    # B-TC rule (owner 2026-11-18, lead 2026-12-19): the capture CLIENT stays OFF the trust cache (tccd denies consent
    # prompts for platform binaries). The draft re-trusted a new Capture hash whenever the installed one was trusted
    # (it is, in the Step 75 cache: an old stager policy). The old hash stays (no predecessor hash is ever dropped);
    # the new Capture hash is NOT added.
    if new_hashes[capture_dest] & {h.hex() for h in prior_hashes} and new_hashes[capture_dest] != old_hashes[capture_dest]:
        raise SystemExit('the new Capture CDHash is already platform-trusted: refuse (B-TC)')
    trust, added = stage.add_trust(prior_trust, sorted(wanted), rekey_release=True)
    if not prior_hashes <= stage.common.trust_hashes(trust):
        raise SystemExit('trust-cache update dropped a predecessor CDHash')
    changes = [{'dest': dest, 'old_sha256': digest(live / 'staging' / row[7]),
                'new_sha256': sha_bytes(payloads[dest]), 'old_cdhashes': sorted(old_hashes[dest]),
                'new_cdhashes': sorted(new_hashes[dest])}
               for row in old_camera for dest in [row[8]]]
    print(f'CAMERA82 {"APPLY" if args.apply else "DRY"} rows=9 archive={sha_bytes(archive)} '
          f'trust={sha_bytes(trust)} added={len(added)} capture_new_hash_trusted=False (old in cache: {capture_trusted})')
    if not args.apply:
        for change in changes:
            print('CAMERA82 row', change['dest'], change['old_sha256'][:12], '->', change['new_sha256'][:12])
        return
    camera_out = kit / 'camera-s36p82'
    if camera_out.exists():
        raise SystemExit(f'{camera_out} already exists')
    shutil.copytree(package, camera_out)
    stage.sync_tree(live / 'staging', tree)
    verify_rows, verify_files = stage.read_staging(live / 'staging')
    if len(verify_rows) != len(rows):
        raise SystemExit('staged row count changed')
    for row in verify_rows:
        if row[0] != UNIT and row[6] != next(old[6] for old in rows if old[8] == row[8]):
            raise SystemExit(f'non-camera row changed: {row[8]}')
        if verify_files[row[7]] != (payloads[row[8]] if row[0] == UNIT else before[row[7]]):
            raise SystemExit(f'staged bytes differ: {row[8]}')
    replace(live / 'userland-update.tar', archive)
    replace(live / 'apply-update.sh', stage.APPLY.format(staging=record['staging'], tar_sha=sha_bytes(archive)).encode(), 0o755)
    for path in (live / 'kernel.macho.trustcache', kit / 'K-s36p82.macho.trustcache'):
        replace(path, trust)
    with tarfile.open(live / 'userland-update.tar') as tar:
        members = [member for member in tar if member.isfile()]
        if {member.name for member in members} != {'userland/' + name for name in tree}:
            raise SystemExit('archive members differ from the staging tree')
        for member in members:
            if tar.extractfile(member).read() != tree[member.name.removeprefix('userland/')][0]:
                raise SystemExit(f'archive read-back differs: {member.name}')
    for entry in record['files']:
        dest = entry['dest']
        if dest not in payloads:
            continue
        data = payloads[dest]
        entry.update(sha256=sha_bytes(data), cdhash=next(iter(new_hashes[dest])) if len(new_hashes[dest]) == 1 else None)
        if data[:4] in stage.FAT_MAGICS:
            entry['slice_cdhashes'] = stage.fat_cdhashes(dest, data)
        else:
            entry.pop('slice_cdhashes', None)
    record['archive_sha256'] = sha_bytes(archive)
    record['desktop_manifest_sha256'] = stage.sha(tree['manifest.tsv'][0])
    record['trust'].update(sha256=sha_bytes(trust), count=len(stage.common.trust_hashes(trust)),
                           added_cdhashes=sorted(set(record['trust']['added_cdhashes']) | set(added)))
    record['camera'] = {'source_commit': signed['source_commit'], 'carried_to': tip, 'package': 'camera-s36p82', 'cdhashes': signed['executables'],
                        'capture_old_hash_in_cache': capture_trusted, 'capture_new_hash_trusted': False, 'staging_sha256': digest(live / 'staging/SHA256SUMS')}
    record.setdefault('rebuilt_carried', []).append({'unit': UNIT, 'source': f"verified B-TC package {signed['source_commit']} carried to {tip}",
                                                     'dests': sorted(payloads)})
    replace(live / 'live.json', (json.dumps(record, indent=2, sort_keys=True) + '\n').encode())
    layer = {'format': 1, 'source_commit': signed['source_commit'], 'carried_to': tip, 'rows': changes, 'archive_sha256': sha_bytes(archive),
             'staging_sha256': digest(live / 'staging/SHA256SUMS'), 'trust_sha256': sha_bytes(trust),
             'added_cdhashes': added, 'capture_old_hash_in_cache': capture_trusted, 'capture_new_hash_trusted': False,
             'cdhashes_json_sha256': digest(camera_out / 'cdhashes.json')}
    (kit / 'logs').mkdir(exist_ok=True)
    replace(kit / 'logs/camera-layer.json', (json.dumps(layer, indent=2, sort_keys=True) + '\n').encode())
    print('CAMERA82 LAYER PASS', kit)


if __name__ == '__main__':
    main()
