#!/usr/bin/env python3
"""Build a full Step 77 volatile/scratch seed from the sealed live staging.

Default is dry validation. --apply mounts a sparse copy, writes the new seed and
requires noninteractive sudo for ownership. It never mounts tablet storage.
"""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess


def load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def main():
    home = Path.home()
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tip')
    parser.add_argument('--source-repo', type=Path, default=home / 'Downloads/XiaomiPad8Pro-Ubuntu/UniXNU-piano')
    parser.add_argument('--repo', type=Path, default=home / 'scratch/wt-s36p55')
    parser.add_argument('--kit', type=Path, required=True)
    parser.add_argument('--base-seed', type=Path, required=True)
    parser.add_argument('--camera-approval', type=Path, required=True)
    parser.add_argument('--source-tree', type=Path, default=home / 'scratch/wt-nam-s37')
    parser.add_argument('--apply', action='store_true')
    args = parser.parse_args()
    tip = subprocess.check_output(['git', '-C', args.source_repo, 'rev-parse', '--verify',
                                   f'{args.tip}^{{commit}}'], text=True).strip()
    for fix in ('95fc7208a', '74b397a38', 'cdd6f93b2', '56fbdb15c'):
        if subprocess.run(['git', '-C', args.source_repo, 'merge-base', '--is-ancestor', fix, tip]).returncode:
            raise SystemExit(f'missing required fix {fix}')
    repo = args.repo.resolve()
    kit = args.kit.resolve()
    live = kit / 'ul-s36p77/live'
    package = kit / 'camera-s36p77'
    out = kit / 'seed-s36p77'
    stage = load(repo / 'tooling/userland/stage.py', 'stage77seed')
    bake = load(repo / 'tooling/camera/extension/bake-sysext.py', 'bake77seed')
    signed = json.loads((package / 'cdhashes.json').read_text())
    if signed['source_commit'] != tip:
        raise SystemExit('camera package is not from TIP')
    if subprocess.check_output(['git', '-C', args.source_tree, 'rev-parse', 'HEAD'], text=True).strip() != tip:
        raise SystemExit('--source-tree must be the clean TIP producer worktree')
    subprocess.run(['python3', '-I', args.source_tree / 'tooling/camera/extension/package-camera.py', package, '--verify'], check=True)
    record = json.loads((live / 'live.json').read_text())
    if record['archive_sha256'] != digest(live / 'userland-update.tar'):
        raise SystemExit('live archive differs from live.json')
    if record['trust']['sha256'] != digest(live / 'kernel.macho.trustcache'):
        raise SystemExit('live trust cache differs from live.json')
    if record.get('camera', {}).get('source_commit') != tip:
        raise SystemExit('the camera layer has not been applied at TIP')
    rows, before = stage.read_staging(live / 'staging')
    tree = {}
    staging = live / 'staging'
    for path in sorted(staging.rglob('*')):
        if path.is_symlink() or (not path.is_file() and not path.is_dir()):
            raise SystemExit(f'unsupported live staging entry: {path}')
        if path.is_file():
            tree[path.relative_to(staging).as_posix()] = (path.read_bytes(), 0o755 if path.stat().st_mode & 0o111 else 0o644)
    built = []
    for row in rows:
        unit, kind, on, mode, owner, group, checksum, staged, dest, label = row
        if unit == 'piano-camera-apps':
            built.append((dict(unit=unit, kind=kind, on=on == '1', mode=mode, owner=f'{owner}:{group}',
                               sha256=checksum, staged=staged, dest=dest, label=label), before[staged]))
    if len(built) != 9:
        raise SystemExit('the live layer does not contain exactly nine camera rows')
    prepared = bake.prepare(args.camera_approval.resolve(), package, signed)
    extension = next(entry for entry in signed['executables'] if entry['identifier'] == bake.EXT)
    trust = (live / 'kernel.macho.trustcache').read_bytes()
    if bytes.fromhex(extension['cdhash']) not in stage.common.trust_hashes(trust):
        raise SystemExit('the new extension CDHash is absent from the live trust cache')
    old_esp = json.loads((repo / 'out/step36p76-pad1/esp-s36p76-pad1/esp.json').read_text())
    expected_pages = old_esp['seed']['pages']
    expected_logical = old_esp['seed']['logical_bytes']
    base = args.base_seed.resolve()
    base_info = stage.common.seed_info(base)
    if base_info['pages'] != expected_pages or base_info['logical_bytes'] != expected_logical:
        raise SystemExit(f'base seed geometry differs from Step 76 pad1 ({expected_pages} pages, {expected_logical} bytes)')
    print(f'SEED77 {"APPLY" if args.apply else "DRY"} TIP={tip} base={base} out={out} '
          f'staged_cdhash={prepared["record"]["staged_cdhash"]} live_rows={len(rows)}')
    if not args.apply:
        return
    if out.exists():
        raise SystemExit(f'{out} already exists')
    out.mkdir(parents=True)
    if subprocess.run(['sudo', '-n', 'true'], capture_output=True).returncode:
        raise SystemExit('camera seed ownership requires noninteractive sudo')
    packed = {}
    ssm = stage.soft_metal()
    command = 'sh /private/var/piano/userland/install.sh --boot'
    with stage.mounted_seed(base, out, packed) as (mount, volume):
        stage.seed_boot_job(mount, ssm.BOOT_JOB, command, ssm.SETTIME, desktop=True, record=packed)
        stage.sync_tree(mount / 'private/var/piano/userland', tree)
        installed = stage.seed_camera_apps(mount, 'private/var/piano/userland', built)
        if len(installed) != 9:
            raise SystemExit('camera apps were not placed completely before the approval bake')
        bake.seed(mount, prepared)
        packed['camera_ownership'] = True
        for path, (data, _mode) in prepared['tree'].items():
            if (mount / path.lstrip('/')).read_bytes() != data:
                raise SystemExit(f'camera approval read-back differs: {path}')
    seed = out / 'scratch-data.img'
    (out / 'kernel.macho.trustcache').write_bytes(trust)
    info = stage.common.seed_info(seed)
    if info['pages'] != expected_pages or info['logical_bytes'] != expected_logical:
        raise SystemExit('output seed geometry changed')
    result = {
        'format': 1, 'source_commit': tip, 'base_seed_sha256': digest(base),
        'live_archive_sha256': record['archive_sha256'], 'live_staging_sha256': digest(staging / 'SHA256SUMS'),
        'camera_approval': prepared['record'], 'outputs': {
            'seed': info, 'trust': {'path': 'kernel.macho.trustcache', 'sha256': digest(out / 'kernel.macho.trustcache')}},
        'installed_store_placeholder': False, 'tablet_device_calls': 0,
    }
    (out / 'userland.json').write_text(json.dumps(result, indent=2, sort_keys=True) + '\n')
    print('SEED77 PASS', seed, info['file_sha256'], 'trust', result['outputs']['trust']['sha256'])


if __name__ == '__main__':
    main()
