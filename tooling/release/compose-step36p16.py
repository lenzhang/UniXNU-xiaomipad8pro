#!/usr/bin/env python3
"""Seal successor ESPs with Step 3.6.15 recovery pairs."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import runpy
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import types

REPO = Path(__file__).resolve().parents[2]
for name in ('persist', 'adt', 'bootmenu'):
    sys.path.insert(0, str(REPO / 'tooling' / name))
import common
import firmware
from picker_assets import sprite_flags
from payload_update import Fat32Image

ROOT = 'EFI/UniXNU/Payloads/k273/kernel.macho'
SEED = 'EFI/UniXNU/Payloads/k273/scratch-data.img'
MENU = 'EFI/UniXNU/unixnu.toml'
PADS = {
    'pad1': ('private:pad1', '73b18bb3c886a6026d0c723f05b790fdb2fe011c38b6aee570f1e095a7309c72'),
    'pad2': ('private:pad2', 'ffef4e6e5be4a5f7113bca89fca0c690e4e2a38e902b51e7663b74e9f444a9c0'),
}
PREDECESSOR_STAGE_SUMS = {
    '15': 'ddffb0e189ffc3f18673cb22081b3db2e5f52d6a161bc0d61155d0898b32551b',
    '18': 'b9c4b09f4833fe8b43d58cfaa73b3d38f303dc3c63e6891b29e33cd85b1cec74',
    '19': '226ff3cd101bd33e4a38305630fe7575c95eaa61677870371b727c321c66d40d',
    '20': '156f39e4acbc398919eef3ec9f6384280ea927089079361a2b6c7a0f87331a65',
    '21': '580201c82e6d084964b6410d9d74bf8edc1eeea22cc1ae579dce475d0f316b7f',
    '22': '14614bcb7f89bfa23ee651972819d5083bc8e42987e374aeed03f5d90981b35a',
    '23': '826b6b0a7504fc139b84f33d8fec8a494795b602e2235bd84b92f64ea47d7618',
}
# {release step: installed predecessor step}. A release admits the live stage and the ESP records of the step this
# names beside the Step 3.6.15 rollback pairs, through --step<N>. Step 3.6.24 was held at NO-GO and never installed, so
# Step 3.6.25 follows the installed Step 3.6.23 through the same --step23 as Step 3.6.24, not the step before it.
INSTALLED_PREDECESSOR = {19: 18, 20: 19, 21: 20, 22: 21, 23: 22, 24: 23, 25: 23}


def sha(data):
    return hashlib.sha256(data).hexdigest()


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def read(path):
    return json.loads(path.read_text())


def write(path, data):
    path.write_text(json.dumps(data, indent=2, sort_keys=True) + '\n')


def clone(source, dest):
    subprocess.run(['/bin/cp', '-c', source, dest], check=True)
    subprocess.run(['/usr/bin/cmp', '-s', source, dest], check=True)


def verify_boot(avbtool, android, pubkey, boot, unsigned, policy):
    with tempfile.TemporaryDirectory(dir=unsigned.parent, prefix='verify-avb.') as temp:
        image = Path(temp) / 'boot.img'
        clone(boot, image)
        subprocess.run([sys.executable, avbtool, 'verify_image', '--image', image,
                        '--key', pubkey], check=True)
    subprocess.run([sys.executable, '-I', REPO / 'tooling/switch/pack-selector.py',
                    '--check-signed', boot, android, '--unsigned', unsigned, policy], check=True)


def archive_rollback(prior_live, local, pins):
    local.mkdir(parents=True)
    for name in ('kernel.macho.trustcache', 'userland-update.tar'):
        clone(prior_live / name, local / name)
    # Roll back the payload, using the current installer's receipt and seal
    # checks even when the archived installer predates those checks.
    shutil.copy2(REPO / 'tooling/userland/install.sh', local / 'install-rollback.sh')
    body = (prior_live / 'apply-update.sh').read_text()
    hook = 'S=${PIANO_USERLAND_ROOT:-}/private/var/piano/userland'
    assert body.count(hook) == 1
    body = body.replace(hook, f'''installer="$(cd "$(dirname "$0")" && pwd -P)/install-rollback.sh"
[ -f "$installer" ] && [ ! -L "$installer" ] &&
    [ "$(shasum -a 256 "$installer" | cut -d' ' -f1)" = {digest(local / 'install-rollback.sh')} ] ||
    {{ echo "apply-update.sh: rollback installer checksum mismatch" >&2; exit 1; }}
{hook}''')
    before_activate = 'exec 3> "$STATE/live.log"'
    assert body.count(before_activate) == 1
    preflight = 'sh "$work/new/install.sh" --check-retirements'
    if preflight in body:
        body = body.replace(preflight, 'sh "$installer" --check-retirements')
    else:
        body = body.replace(before_activate, '''PIANO_USERLAND_LOCK_HELD="$STATE/install.lock" PIANO_USERLAND_STAGE="$work/new" \\
    sh "$installer" --check-retirements
''' + before_activate)
    launch = 'nohup sh "$S/install.sh" --live'
    assert body.count(launch) == 1
    body = body.replace(launch, 'PIANO_USERLAND_STAGE="$S" nohup sh "$installer" --live')
    (local / 'apply-update.sh').write_text(body)
    (local / 'apply-update.sh').chmod(0o755)
    pins['userland_rollback'] = {path.name: digest(path) for path in sorted(local.iterdir())}


def rebuilt_kernel_pins(out, release):
    """Use the audited KC artifacts copied into this release directory."""
    pins = {}
    for lane, suffix in (('beta1', ''), ('26c60', '_26c60')):
        kc = out / f'KC-{release}-{lane}.bin'
        kernel = out / f'K-{release}{"-26c60" if suffix else ""}.macho'
        audit = read(kc.with_name(kc.stem + '-audit.json'))
        assert audit['mh_fileset'] and audit['fileset_entries'] > 0
        pins[f'kc{suffix}_sha256'] = digest(kc)
        pins[f'kernel{suffix}'] = {'sha256': digest(kernel), 'uuid': audit['kernel_uuid']}
    return pins


def copy_audited_kernels(source, out, release, audited_step):
    provenance = read(source / 'kc-provenance.json')
    assert provenance['release'] == f'Step 3.6.{audited_step}'
    audited_release = f's36p{audited_step}'
    for lane, kernel_suffix in (('beta1', ''), ('26c60', '-26c60')):
        record = provenance['lanes'][lane]
        audit = record['audit']
        assert audit['result'] == 'PASS'
        for entry, filename in (
            (record['standalone_kernel'], f'K-{audited_release}{kernel_suffix}.macho'),
            (record['kc'], f'KC-{audited_release}-{lane}.bin'),
            (audit['fileset_report'], f'KC-{audited_release}-{lane}-audit.json'),
        ):
            original = source / filename
            assert entry['path'] == filename and digest(original) == entry['sha256'], original
            clone(original, out / filename.replace(audited_release, release))
    clone(source / 'kc-provenance.json', out / 'kc-provenance.json')


# From Step 3.6.23 on every firmware file the forward collection pins must be on the forward ESP: a pin the predecessor ESP
# lacks (Merge #141's private PianoAudio/mic-ns.bin) is added from --firmware-dir, checked against the pin; never silently left
# out, which would leave the kext's loader with PIANO_FW_NOT_FOUND on the installed boot.
ESP_FIRMWARE_STEP = 23


def esp_firmware_additions(kc_bytes, files, firmware_dir):
    """{ESP path: bytes} that the forward ESP (FILES: {path: bytes}) must gain for the pins in KC_BYTES. A pinned file the ESP
    holds with another size or SHA-256, or one that is missing with no checked copy in FIRMWARE_DIR (out/firmware's layout:
    DIR/<pin path>), is refused. No hash of a private pin is printed."""
    added = {}
    for pin in firmware.pins_in(kc_bytes):
        path = f'{firmware.ESP_DIR}/{pin["path"]}'
        private = ' (a private pin: no hash shown)' if pin['private'] else ''
        have = files.get(path)
        if have is not None:
            if len(have) != pin['size'] or sha(have) != pin['sha256']:
                raise SystemExit(f'{path}: the forward ESP holds another file than the collection pins{private}')
            continue
        if firmware_dir is None:
            raise SystemExit(f'the collection pins {path}, which the forward ESP lacks: pass --firmware-dir DIR '
                             f'with DIR/{pin["path"]}{private}')
        found, problems = firmware.staged([pin], firmware_dir)
        if problems:
            raise SystemExit(f'the collection pins {path}; in --firmware-dir: {problems[0][1]}{private}')
        added[path] = found[0][1]
    return added


def add_esp_files(image, added):
    """Write ADDED ({ESP path: bytes}, paths the image lacks) into IMAGE in place and refresh the FSInfo free count."""
    fat = Fat32Image(image)
    for path, data in sorted(added.items()):
        fat.scan()
        assert path.casefold() not in {k.casefold() for k in common.fat32_read(image)['files']}, path
        fat.replace_file(path, data)
    info_sector, backup_sector = struct.unpack_from('<HH', fat.data, 48)
    table = fat.data[fat.fat_off[0] + 8:fat.fat_off[0] + 4 * (fat.clusters + 2)]
    free = [index for index, (entry,) in enumerate(struct.iter_unpack('<I', table), 2) if not entry & 0x0fffffff]
    for sector in (info_sector, backup_sector + info_sector):
        offset = sector * fat.sector
        if fat.data[offset:offset + 4] == b'RRaA' and fat.data[offset + 484:offset + 488] == b'rrAa':
            struct.pack_into('<II', fat.data, offset + 488, len(free), free[0] if free else 0xffffffff)
    fat.flush()


def check_fat(image):
    check = subprocess.run(['/sbin/fsck_msdos', '-n', image], capture_output=True, text=True, check=True)
    assert 'MODIFIED' not in check.stdout + check.stderr
    return check.stdout.splitlines()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sprite_flags(parser)
    for name in ('predecessor', 'out', 'ledger_root', 'avbtool', 'android_boot'):
        parser.add_argument(name, type=Path)
    parser.add_argument('--step', type=int, choices=(16, 17, 18, 19, 20, 21, 22, 23, 24, 25), default=16)
    parser.add_argument('--audited-kc-dir', type=Path, help='audited Step 3.6.17 or 3.6.20 through 3.6.25 KC inputs')
    parser.add_argument('--step18', type=Path, help='verified Step 3.6.18 predecessor kit for Step 3.6.19')
    parser.add_argument('--step19', type=Path, help='verified Step 3.6.19 predecessor kit for Step 3.6.20')
    parser.add_argument('--step20', type=Path, help='verified Step 3.6.20 predecessor kit for Step 3.6.21')
    parser.add_argument('--step21', type=Path, help='verified Step 3.6.21 predecessor kit for Step 3.6.22')
    parser.add_argument('--step22', type=Path, help='verified Step 3.6.22 predecessor kit for Step 3.6.23')
    parser.add_argument('--step23', type=Path, help='verified Step 3.6.23 predecessor kit for Steps 3.6.24 and 3.6.25')
    parser.add_argument('--firmware-dir', type=Path, help='Step 3.6.23 on: checked copies (DIR/<pin path>) of the firmware '
                        'files the collection pins and the predecessor ESP lacks, e.g. DIR/PianoAudio/mic-ns.bin')
    args = parser.parse_args()
    if (args.step >= 18) != (args.audited_kc_dir is not None):
        parser.error('--audited-kc-dir is required only for Steps 3.6.18 through 3.6.25')
    for prior_step in sorted(set(INSTALLED_PREDECESSOR.values())):
        followers = [step for step, prior in INSTALLED_PREDECESSOR.items() if prior == prior_step]
        if (getattr(args, f'step{prior_step}') is not None) != (args.step in followers):
            parser.error(f'--step{prior_step} is required only for Step 3.6.{followers[0]}'
                         + (f' and Step 3.6.{followers[-1]}' if len(followers) > 1 else ''))
    if args.firmware_dir is not None and (args.step < ESP_FIRMWARE_STEP or not args.firmware_dir.is_dir()):
        parser.error(f'--firmware-dir is a directory, from Step 3.6.{ESP_FIRMWARE_STEP} on')
    assert digest(args.avbtool) == 'e5a664a38db623da00f080219bc0ee60a640a9dc4a872803616fae4938ac749b'
    out = args.out.resolve()
    prior = args.predecessor.resolve()
    release = f's36p{args.step}'
    kit = out / f'inst-{release}'
    old = prior / 'inst-s36p15'
    live = out / f'ul-{release}/live'
    prior_live = prior / 'ul-s36p15/live'
    # Check the inherited selector before copying any release files. Older
    # kits can lack provenance or carry metadata from another build.
    policy = '--allow-neutral-sprites' if args.allow_neutral_sprites else '--require-private-sprites'
    packed = old / 'boot/boot-piano-selector-s36p15-v12.img'
    packer = runpy.run_path(str(REPO / 'tooling/switch/pack-selector.py'))
    try:
        sprites = packer['selector_sprites'](packed, allow_neutral=args.allow_neutral_sprites)
    except (OSError, ValueError) as error:
        parser.error(str(error))
    pins = read(old / 'pins.json')
    status = read(live / 'live.json')
    trust = (out / f'K-{release}.macho.trustcache').read_bytes()
    assert sha(trust) == status['trust']['sha256'] == digest(live / 'kernel.macho.trustcache')
    assert digest(live / 'userland-update.tar') == status['archive_sha256']
    assert digest(prior_live / 'userland-update.tar') == pins['archive_sha256']
    assert digest(prior_live / 'staging/SHA256SUMS') == pins['stage_sums_sha256']
    alternate = args.step18 or args.step19 or args.step20 or args.step21 or args.step22 or args.step23
    if alternate:
        alternate = alternate.resolve()
        alternate_step = str(INSTALLED_PREDECESSOR[args.step])
        alternate_release = f's36p{alternate_step}'
        alternate_kit = alternate / f'inst-{alternate_release}'
        alternate_pins = read(alternate_kit / 'pins.json')
        pins['live_predecessors'] = {step: PREDECESSOR_STAGE_SUMS[step] for step in ('15', alternate_step)}
        assert pins['stage_sums_sha256'] == pins['live_predecessors']['15']
        assert (digest(alternate / f'ul-{alternate_release}/live/staging/SHA256SUMS') ==
                alternate_pins['stage_sums_sha256'] == pins['live_predecessors'][alternate_step])
        if args.step >= 20:
            assert status['installed_trust_sha256'] == alternate_pins['trust_sha256']

    release_helpers = types.ModuleType('release')
    release_helpers.sha = sha
    sys.modules['release'] = release_helpers
    replace = runpy.run_path(str(REPO / 'tooling/w49-ultimate-r5u9d/esp_payloads.py'))['replace_esp_payloads']
    del sys.modules['release']
    if args.audited_kc_dir:
        copy_audited_kernels(args.audited_kc_dir, out, release,
                             {20: 20, 21: 21, 22: 22, 23: 23, 24: 24, 25: 25}.get(args.step, 17))
    new_kernels = rebuilt_kernel_pins(out, release) if args.step >= 17 else {}
    old_tag = pins['tag']
    tag = f"k{new_kernels['kc_sha256'][:8]}" if new_kernels else old_tag
    replacements = {ROOT + '.trustcache': trust}
    if new_kernels:
        replacements[ROOT] = (out / f'KC-{release}-beta1.bin').read_bytes()
    if args.step >= ESP_FIRMWARE_STEP:
        # Both lanes pin the same files: the 26C60 collection boots from the same ESP firmware directory.
        lane_pins = [firmware.pins_in((out / f'KC-{release}-{lane}.bin').read_bytes()) for lane in ('beta1', '26c60')]
        assert lane_pins[0] == lane_pins[1], 'the two collections pin different firmware files'
    for folder in ('fd', 'boot'):
        (kit / folder).mkdir(parents=True)
        for source in sorted((old / folder).iterdir()):
            clone(source, kit / folder / source.name.replace('s36p15', release))
    boot_dir = kit / 'boot'
    unsigned = boot_dir / f'boot-piano-selector-{release}-v12.img'
    pubkey = boot_dir / 'boot-signing.pub.pem'
    for record in (boot_dir / 'boot-v12.json', unsigned.with_suffix(unsigned.suffix + '.avb.json')):
        write(record, {**read(record), **sprites})

    for pad, (serial, expected_seed) in PADS.items():
        old_pins = pins['pads'][pad]
        old_persist = old / 'persist' / pad
        old_esp = old_persist / f'esp-s36p15-{pad}-{old_tag}.img'
        old_selector = old_persist / f'boot-piano-selector-s36p15-v12-{pad}-signed.img'
        selector = boot_dir / f'boot-piano-selector-{release}-v12-{pad}-signed.img'
        old_meta = read(old_esp.with_suffix('.json'))
        if alternate:
            old_pins['live_esps'] = {'15': {'image': old_esp.name, 'sha256': old_pins['new']}}
            alternate_esp = alternate_kit / 'persist' / pad / f"esp-{alternate_release}-{pad}-{alternate_pins['tag']}.img"
            alternate_meta = read(alternate_esp.with_suffix('.json'))
            alternate_pad = alternate_pins['pads'][pad]
            assert alternate_meta['sha256'] == alternate_pad['new'] == digest(alternate_esp)
            assert alternate_meta['seed'] == old_meta['seed']
            assert alternate_pad['signed_boot']['sha256'] == old_pins['signed_boot']['sha256']
            assert (alternate_pad['rollback']['image'], alternate_pad['rollback']['sha256']) == (old_esp.name, old_pins['new'])
            old_pins['live_esps'][alternate_step] = {'image': alternate_esp.name, 'sha256': alternate_pad['new']}
        admissible = old_pins['live_esps'].values() if alternate else (
            {'image': old_esp.name, 'sha256': old_pins['new']},)
        ledger = read(args.ledger_root / serial / 'installed.json')
        assert any((ledger['image'], ledger['sha256']) == (entry['image'], entry['sha256'])
                   for entry in admissible)
        assert old_meta['sha256'] == old_pins['new'] == digest(old_esp)
        assert old_meta['seed']['identity_sha256'] == ledger['seed']['identity_sha256']
        assert old_meta['files'][ROOT] == pins['kc_sha256']
        assert old_meta['files'][ROOT + '.trustcache'] == pins['trust_sha256']
        assert digest(selector) == digest(old_selector) == old_pins['signed_boot']['sha256']
        verify_boot(args.avbtool, args.android_boot, pubkey, selector, unsigned, policy)
        verify_boot(args.avbtool, args.android_boot, pubkey, old_selector, unsigned, policy)

        local = kit / 'persist' / pad
        final = kit / 'esp' / pad / tag
        local.mkdir(parents=True)
        final.mkdir(parents=True)
        image = local / f'esp-{release}-{pad}-{tag}.img'
        layout, extents, unchanged = replace(Fat32Image, old_esp, image, old_meta['files'], replacements)
        added = {}
        if args.step >= ESP_FIRMWARE_STEP:
            added = esp_firmware_additions(replacements[ROOT], common.fat32_read(image)['files'], args.firmware_dir)
            if added:
                add_esp_files(image, added)
                print(f'PASS {pad}: added {len(added)} pinned firmware file(s) the predecessor ESP lacks: '
                      + ', '.join(sorted(added)), flush=True)
        image_hash = digest(image)
        fat = common.fat32_read(image, expected_sha=image_hash)
        assert not fat['problems'] and all(fat[k] == v for k, v in old_meta['fat32'].items())
        files = fat['files']
        hashes = {name: sha(data) for name, data in files.items()}
        assert hashes == {**old_meta['files'], **{name: sha(data) for name, data in {**replacements, **added}.items()}}
        if args.step >= ESP_FIRMWARE_STEP:
            assert not esp_firmware_additions(replacements[ROOT], files, None)
        assert common.check_esp_payloads(files, old_meta) == old_meta['ram_window']
        fsck = check_fat(image)
        print(f'PASS {pad}: forward ESP fsck_msdos -n', flush=True)
        for name, wanted in hashes.items():
            assert sha(subprocess.check_output(['mtype', '-i', image, '::/' + name])) == wanted, name
        with tempfile.TemporaryDirectory(dir=out / 'tmp', prefix=f'{pad}-seed.') as folder:
            paths = [Path(folder) / 'before', Path(folder) / 'after']
            for esp, target in zip((old_esp, image), paths):
                with target.open('wb') as stream:
                    subprocess.run(['mtype', '-i', esp, '::/' + SEED], stdout=stream, check=True)
                assert digest(target) == old_meta['seed']['file_sha256'] == expected_seed
            subprocess.run(['/usr/bin/cmp', *paths], check=True)
            if alternate:
                with paths[1].open('wb') as stream:
                    subprocess.run(['mtype', '-i', alternate_esp, '::/' + SEED], stdout=stream, check=True)
                subprocess.run(['/usr/bin/cmp', *paths], check=True)

        rollback = {'image': old_esp.name, 'sha256': old_pins['new']}
        rollback_boot = {'boot_a': old_selector.name, 'esp': old_esp.name, 'sha256': digest(old_selector)}
        (final / 'kernel.macho.adt').write_bytes(files[ROOT + '.adt'])
        (final / 'unixnu.toml').write_bytes(files[MENU])
        metadata = dict(old_meta, image=image.name, variant=f'step3.6.{args.step}', sha256=image_hash,
                        files=hashes, trust={'sha256': sha(trust)}, rollback=rollback)
        if new_kernels:
            metadata['kc'] = {'sha256': new_kernels['kc_sha256'], 'kernel': new_kernels['kernel']}
        metadata['adt'] = dict(old_meta['adt'], path=str(final / 'kernel.macho.adt'))
        metadata['step36'] = dict(old_meta['step36'], base_sha256=old_meta['sha256'],
                                  base_path=str(old_esp), replaced=sorted(replacements), layout=layout,
                                  **({'added_from_firmware_dir': sorted(added)} if added else {}),
                                  changed_ranges=extents, outside_bytes_verified=unchanged,
                                  fat_files_mtype_verified=len(hashes), fsck=fsck)
        write(image.with_suffix('.json'), metadata)
        write(final / 'esp.json', dict(metadata, image='esp.img'))
        (final / 'esp.img.sha256').write_text(f'{image_hash}  esp.img\n')
        image.chmod(0o444)
        os.chflags(image, stat.UF_IMMUTABLE)
        (final / 'esp.img').symlink_to(os.path.relpath(image, final))
        (out / f'esp-{release}-{pad}').symlink_to(os.path.relpath(final, out), target_is_directory=True)
        for source in (old_esp, old_esp.with_suffix('.json'), old_selector, selector, unsigned):
            clone(source, local / source.name)
        if alternate:
            for source in (alternate_esp, alternate_esp.with_suffix('.json')):
                clone(source, local / source.name)
        rollback_image = local / old_esp.name
        check_fat(rollback_image)
        os.chflags(rollback_image, stat.UF_IMMUTABLE)
        print(f'PASS {pad}: rollback ESP fsck_msdos -n', flush=True)
        boot_record = read(old_persist / 'boot-v12-s36p15.json')
        boot_record['images'][unsigned.name] = boot_record['images'].pop(unsigned.name.replace(release, 's36p15'))
        boot_record['signed'] = {selector.name: old_pins['signed_boot'], old_selector.name: old_pins['signed_boot']}
        boot_record.update(rollback=rollback_boot, status='AVB verified offline', **sprites)
        write(local / f'boot-v12-{release}.json', boot_record)
        old_pins.update(new=image_hash, rollback=rollback, rollback_boot=rollback_boot,
                        esp_allocated=image.stat().st_blocks * 512,
                        rollback_allocated=(local / old_esp.name).stat().st_blocks * 512)
        archive_rollback(prior_live, kit / 'rollback-userland' / pad, old_pins)
        print(f'PASS {pad}: {len(hashes)} FAT files verified, ESP {image_hash}, cmp Data seed {expected_seed}',
              flush=True)

    shutil.copytree(old / 'pad-side', kit / 'pad-side')
    shutil.copy2(REPO / 'tooling/regress/checks.tsv', kit / 'checks.tsv')
    pins.update(new_kernels)
    pins.update(tag=tag, predecessor_stage_sums_sha256=pins['stage_sums_sha256'],
                stage_sums_sha256=digest(live / 'staging/SHA256SUMS'),
                trust_sha256=sha(trust), archive_sha256=status['archive_sha256'],
                apply_sha256=digest(live / 'apply-update.sh'), checks_sha256=digest(kit / 'checks.tsv'))
    write(kit / 'pins.json', pins)
    (kit / 'FINAL-TAG').write_text(tag + '\n')


if __name__ == '__main__':
    main()
