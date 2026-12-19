#!/usr/bin/env python3
"""Read-only Step 78 artifact verifier and hash inventory.

verify78.py TIP [--kit PATH] [--kc-kit PATH] [--step77 PATH] [--ram-record PATH]
Every check is host-only; no build, signing, boot or install is performed.
"""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import subprocess
import sys

ROOT = 'EFI/UniXNU/Payloads/k273/kernel.macho'
SEED = ROOT.rsplit('/', 1)[0] + '/scratch-data.img'
MENU = 'EFI/UniXNU/unixnu.toml'


def load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def read(path):
    return json.loads(Path(path).read_text())


def main():
    home = Path.home()
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tip')
    parser.add_argument('--source-repo', type=Path, default=home / 'Downloads/XiaomiPad8Pro-Ubuntu/UniXNU-piano')
    parser.add_argument('--repo', type=Path, default=home / 'scratch/wt-s36p55')
    parser.add_argument('--kit', type=Path)
    parser.add_argument('--kc-kit', type=Path, default=Path('/Volumes/extssd2tb/scratch/s36p78-staging/audited-kcs-s36p78'))
    parser.add_argument('--step77', type=Path)
    parser.add_argument('--ram-record', type=Path)
    parser.add_argument('--source-tree', type=Path, default=home / 'scratch/wt-nam-s37')
    args = parser.parse_args()
    repo = args.repo.resolve()
    kit = (args.kit or repo / 'out/step36p78-pad1').resolve()
    old = (args.step77 or repo / 'out/step36p77-pad1').resolve()
    kcd = args.kc_kit.resolve()
    tip = subprocess.check_output(['git', '-C', args.source_repo, 'rev-parse', '--verify', f'{args.tip}^{{commit}}'], text=True).strip()
    load(Path(__file__).resolve().with_name('tipcheck78.py'), 'tipcheck78verify').check(args.source_repo, tip)
    prov = read(kcd / 'kc-provenance.json')
    assert prov['release'] == 'Step 3.6.78' and prov['source_commit'] == tip
    assert prov['lane_mode'] == 'one-lane' and prov['lanes']['beta1']['audit']['result'] == 'PASS'
    kc_sha = prov['lanes']['beta1']['kc']['sha256']
    kernel_sha = prov['lanes']['beta1']['standalone_kernel']['sha256']
    assert digest(kcd / 'KC-s36p78-beta1.bin') == kc_sha
    assert digest(kcd / 'K-s36p78.macho') == kernel_sha
    manifest = read(kit / 'manifest.json')
    assert manifest['kc_source_commit'] == tip
    live_dir = kit / 'ul-s36p78/live'
    live = read(live_dir / 'live.json')
    assert live['archive_sha256'] == digest(live_dir / 'userland-update.tar')
    trust_sha = digest(live_dir / 'kernel.macho.trustcache')
    assert live['trust']['sha256'] == trust_sha == digest(kit / 'K-s36p78.macho.trustcache')
    package = kit / 'camera-s36p78'
    signed = read(package / 'cdhashes.json')
    assert signed['source_commit'] == tip and live['camera']['source_commit'] == tip
    if subprocess.run(['git', '-C', args.source_tree, 'rev-parse', 'HEAD'], capture_output=True, text=True).stdout.strip() == tip:
        subprocess.run([sys.executable, '-I', args.source_tree / 'tooling/camera/extension/package-camera.py', package, '--verify'], check=True)
    stage = load(repo / 'tooling/userland/stage.py', 'stage78verify')
    trusted = stage.common.trust_hashes((live_dir / 'kernel.macho.trustcache').read_bytes())
    cdhashes = {}
    for exe in signed['executables']:
        cdhashes[exe['identifier']] = exe['cdhash']
        path = package / exe['path']
        assert digest(path) == exe['sha256']
        if exe['identifier'] != 'com.unixnu.PianoCameraCapture':
            assert bytes.fromhex(exe['cdhash']) in trusted, exe['identifier']
        else:
            assert bytes.fromhex(exe['cdhash']) not in trusted, 'Capture client must stay off the trust cache'
    old_live = read(old / 'ul-s36p77/live/live.json')
    old_trusted = stage.common.trust_hashes((old / 'ul-s36p77/live/kernel.macho.trustcache').read_bytes())
    assert old_trusted <= trusted, 'Step 77 CDHashes were dropped'
    esp = read(kit / 'esp-s36p78-pad1/esp.json')
    old_esp = read(old / 'esp-s36p77-pad1/esp.json')
    assert esp['files'][ROOT] == kc_sha
    assert esp['files'][ROOT + '.trustcache'] == trust_sha
    assert esp['seed']['bytes'] == 32 and esp['seed'] == old_esp['seed']
    assert esp['files'][SEED] == old_esp['files'][SEED]
    for entry, line in esp['cmdlines'].items():
        if entry.startswith('macos-27.3'):
            words = line.split()
            assert not any(word.startswith('piano-dpu-yuv') for word in words), entry
    default_line = esp['cmdlines']['macos-27.3'].split()
    assert 'data-persist=2' in default_line and not any(x.startswith('piano-reset-after') for x in default_line)
    boot_args = load(repo / 'tooling/adt/boot_args.py', 'bootargs78verify')
    adt_path = kit / 'esp-s36p78-pad1/kernel.macho.adt'
    for name, line in boot_args.sets(boot_args.load(adt_path.read_bytes())).items():
        assert not any(word.startswith('piano-dpu-yuv') for word in line.split()), name
    seed_record = kit / 'seed-s36p78/userland.json'
    seed = read(seed_record) if seed_record.is_file() else None
    if seed is not None:
        assert seed['source_commit'] == tip and not seed['installed_store_placeholder']
        assert seed['camera_approval']['staged_cdhash'] == cdhashes['com.unixnu.PianoCamera.Extension']
        assert seed['outputs']['trust']['sha256'] == trust_sha
        assert seed['outputs']['seed']['pages'] == old_esp['seed']['pages']
        assert seed['outputs']['seed']['logical_bytes'] == old_esp['seed']['logical_bytes']
        assert digest(kit / 'seed-s36p78/scratch-data.img') == seed['outputs']['seed']['file_sha256']
    pins = read(kit / 'inst-s36p78/pins.json')
    old_pins = read(old / 'inst-s36p77/pins.json')
    assert pins['pads']['pad1']['signed_boot']['sha256'] == old_pins['pads']['pad1']['signed_boot']['sha256']
    assert pins['pads']['pad1']['rollback']['sha256'] == old_pins['pads']['pad1']['new']
    subprocess.run(['shasum', '-a', '256', '-c', 'SHA256SUMS'], cwd=kit, check=True, stdout=subprocess.DEVNULL)
    subprocess.run(['shasum', '-a', '256', '-c', 'SHA256SUMS'], cwd=kcd, check=True, stdout=subprocess.DEVNULL)
    if args.source_tree.resolve().is_dir() and subprocess.run(['git', '-C', args.source_tree, 'rev-parse', 'HEAD'],
            capture_output=True, text=True).stdout.strip() == tip:
        subprocess.run([sys.executable, '-I', args.source_tree / 'tooling/k27/check-args-defaults.py', args.source_tree], check=True)
    hashes = {
        'tip': tip, 'kc_beta1': kc_sha, 'kernel_beta1': kernel_sha,
        'kc_audit_json': digest(kcd / 'KC-s36p78-beta1-audit.json'),
        'pure': live['metal']['bundle_files']['Contents/MacOS/NativeAdrenoMetal'],
        'direct': live['direct_a830']['libpiano_a830_direct.dylib']['sha256'],
        'archive': live['archive_sha256'], 'stage_sums': digest(live_dir / 'staging/SHA256SUMS'),
        'trust_cache': trust_sha, 'camera_cdhashes': cdhashes,
        'cdhashes_json': digest(package / 'cdhashes.json'),
        'esp': esp['sha256'], 'menu': esp['files'][MENU], 'adt': digest(adt_path),
        'boot_a_signed': pins['pads']['pad1']['signed_boot']['sha256'],
        'rollback_esp': pins['pads']['pad1']['rollback']['sha256'],
        'rollback_boot_a': pins['pads']['pad1']['rollback_boot']['sha256'],
    }
    if seed is not None:
        hashes['seed_image'] = seed['outputs']['seed']['file_sha256']
        hashes['seed_record'] = digest(seed_record)
    if args.ram_record:
        ram = read(args.ram_record)
        assert ram['source_commit'] == tip and ram['mode'].startswith('installed-store')
        assert ram['kc_sha256'] == kc_sha and ram['trust_sha256'] == trust_sha
        assert ram['seed_sha256'] == esp['files'][SEED]
        assert digest(ram['image']) == ram['image_sha256']
        hashes['ram_image'] = ram['image_sha256']
        hashes['ram_record'] = digest(args.ram_record)
    print('STEP78_HASHES ' + json.dumps(hashes, sort_keys=True))
    print('VERIFY78 PASS: KC/audit, governed menu+ADT, camera+trust, ESP+rollback, kit sums' +
          (', full seed' if seed is not None else '') + (', RAM record' if args.ram_record else ''))


if __name__ == '__main__':
    main()
