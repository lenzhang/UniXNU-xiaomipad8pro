# SPDX-License-Identifier: GPL-2.0-or-later
"""Private build inputs. Git supplies the lock, never the bytes or the supplier's paths."""
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import tarfile
import tempfile
import tomllib
import urllib.request

REPO = Path(__file__).resolve().parents[2]
LOCK = REPO / 'pins/inputs.lock'
AVB = 'upstream/xiaomipad-8pro-mainline-1.1.0/tools/local/aosp-avb/avbtool.py'
MKBOOT = 'host-tools/aosp-mkbootimg-prefetched'


def sources(site):
    """Only named build materials. Never copy a whole checkout, kit, env file or backup."""
    data = tomllib.loads(site.read_text())
    names = {'home': str(Path.home()), 'repo': data['repo'], 'work': data['work']}

    def path(section, key):
        value = os.environ.get(key) or data.get(section, {}).get(key) or data.get('env', {})[key]
        for _ in range(2):  # site.toml permits {work} starting with {repo}
            value = re.sub(r'\{(\w+)\}', lambda m: names[m[1]], value)
        return Path(value).expanduser()

    base_trust = Path(names['repo']) / 'out/inputs/kernel.macho.trustcache'
    result = {
        'k273/kc/kc273-mac17j.bin': path('kernel_env', 'K273_KC'),
        'k27/kc27.bin': path('collection_env', 'IOMFB_ABI_REFERENCE_KC'),
        'kernel/reference.macho': path('kernel_env', 'K27_REFERENCE_KERNEL'),
        'kernel/ld-classic': path('kernel_env', 'LD_CLASSIC'),
        'kernel/kdk.tar': path('kernel_env', 'K27_KDK_HEADERS'),
        'kernel/baseline.tar': path('kernel_env', 'K27_BASELINE_DIR'),
        'k27-kext-sdk.tar': path('collection_env', 'PIANO_K27_SDK'),
        'piano-boot.dtb': path('inputs', 'piano-boot.dtb'),
        'kernel.macho.trustcache': Path(data.get('env', {}).get('K273_BASE_TRUST', base_trust)),
    }
    # A test checkout may have a synthetic out/ir fixture. Take the shipped resource.
    ir = os.environ.get('IR_LIB') or data.get('env', {}).get('IR_LIB')
    if ir:
        result['ir/irlib.bin'] = Path(ir)
    else:
        result['ir/irlib.bin'] = next(path('kit', 'base_kit').glob('*/live/staging/files/*/irlib.bin'), None)
        if not result['ir/irlib.bin']:
            raise SystemExit('Set IR_LIB to the full Piano Remote resource')
    fw = path('env', 'PIANO_GPU_FW')
    gpu = json.loads((REPO / 'package/PianoA830/board/piano-gpu-firmware.json').read_text())
    for name in ['foursemi/piano/fs19xx.fsm', 'nanosic/piano/MCU_Upgrade.bin', 'qcom/sm8750/vpu35_4v.mbn',
                 'novatek/piano/novatek_nt36532_piano_fw_boe.bin', 'novatek/piano/novatek_nt36532_piano_fw_csot.bin',
                 *(row['source'] for row in gpu['firmware']['files'].values())]:
        result['firmware/' + name] = fw / name
    result['firmware/npu.tar'] = fw / 'npu'
    for name in [AVB, MKBOOT + '/mkbootimg.py', MKBOOT + '/gki/generate_gki_certificate.py',
                 'release/boot/boot-profile.json', 'release/boot/boot-ram-maintenance.img']:
        result['v110/' + name] = path('env', 'PIANO_V110') / name
    return result


def describe(path):
    with path.open('rb') as f:
        return {'size': os.fstat(f.fileno()).st_size, 'sha256': hashlib.file_digest(f, 'sha256').hexdigest()}


def archive(root, stream):
    # Only the regular file bytes and relative names matter. The baseline is a directory
    # of symlinks into the donor's checkout. Materialize those bytes, never their targets.
    if not root.is_dir():
        raise FileNotFoundError(root)
    with tarfile.open(fileobj=stream, mode='w|') as out:
        for p in sorted(root.rglob('*')):
            if p.is_file():
                item = tarfile.TarInfo(p.relative_to(root).as_posix())
                item.size = p.stat().st_size
                with p.open('rb') as src:
                    out.addfile(item, src)


def pack(paths, store, pins):
    store.mkdir(mode=0o700, parents=True, exist_ok=True)
    rows = {}
    with tempfile.TemporaryDirectory(dir=store) as tmp:
        blob = Path(tmp) / 'input'
        for name, source in sorted(paths.items()):
            try:
                if name.endswith('.tar'):
                    with blob.open('wb') as out:
                        archive(source, out)
                else:
                    shutil.copyfile(source, blob)
                row = rows[name] = describe(blob)
            except OSError as e:
                raise SystemExit(f'{name}: cannot pack ({e.strerror or type(e).__name__})') from None
            if pins.get(name) == row:
                blob.chmod(0o400)
                blob.replace(store / row['sha256'])
    # A candidate for review, never trusted by the receiver and never written into Git.
    (store / 'inputs.lock').write_text(json.dumps(rows, indent=2, sort_keys=True) + '\n')
    if rows != pins:
        changed = [k for k in sorted(set(rows) | set(pins)) if rows.get(k) != pins.get(k)]
        raise SystemExit('Inputs differ from Git. Review the candidate inputs.lock and repack: ' + ', '.join(changed))


def fetch(store, dest, pins):
    """Verify the whole set before exposing the new directory. The caller owns dest."""
    dest.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dest.parent) as tmp:
        staged = Path(tmp) / 'inputs'
        for name, pin in pins.items():
            target = staged / name
            target.parent.mkdir(parents=True, exist_ok=True)
            digest = pin['sha256']
            try:
                src = (urllib.request.urlopen(store.rstrip('/') + '/' + digest)
                       if store.startswith(('http://', 'https://')) else (Path(store) / digest).open('rb'))
                with src, target.open('wb') as dst:
                    shutil.copyfileobj(src, dst)
            except OSError as e:
                raise SystemExit(f'{name}: cannot read input ({type(e).__name__})') from None
            if describe(target) != pin:
                raise SystemExit(f'{name}: size or SHA-256 mismatch')
            if name.endswith('.tar'):
                with tarfile.open(target) as archive_file:
                    archive_file.extractall(target.with_suffix(''), filter='data')
                target.unlink()
            elif name == 'kernel/ld-classic':
                target.chmod(0o700)
        staged.rename(dest)
