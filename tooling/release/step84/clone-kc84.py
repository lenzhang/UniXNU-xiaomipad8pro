#!/usr/bin/env python3
"""Prepare a Step 3.6.84 KC workspace from the audited Step 65 templates (the Step 78 recipe, scope widened).

Step 82 added the idle-wakeup kexts (NativeRamBlock, PianoBluetooth, PianoDwc3, PianoTorch, PianoUsbHost, PianoWifi)
to the scope; Step 80 added the desktop-heat DVFS fix (PianoA830 + PianoThermal + its build script) and the PianoVideo arena
fix to the KC scope. The whole kext set is rebuilt from the TIP snapshot either way; the scope list only states
which kexts a step is meant to change. The kit keeps the Step 78 recipe label (KC-s36p78-beta1.bin).

Default mode is a read-only dry run. --prepare copies templates; it never builds.
"""
import argparse
import fnmatch
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

BASE = 'aebedae00eb3093a6ba00936b54726bf1d7369c5'
OLD_BASE = '2869da8eded177a769f9eddbc9c779477b2be1db'
OLD_WORK = 'kc-cursor-1217'
NEW_WORK = 'kc-s84-1220'
KIT_DEFAULT = '/Volumes/extssd2tb/scratch/s36p78-staging/audited-kcs-s36p78'
# configs/userland.toml is the userland manifest (Steps 3.6.66-76 changed it): no KC build step reads it.
ALLOWED = (
    'configs/userland.toml',
    'package/NativeGopDisplay/', 'package/PianoDpu/', 'package/PianoFastrpc/', 'package/include/',
    'package/PianoA830/', 'package/PianoThermal/', 'package/PianoVideo/', 'tooling/k27/build-native-piano-thermal.sh',
    'package/PianoCdsp/',   # Step 81: smooth2 round 2 (038dba6fe, IPC watchdog 250 ms while the doorbells are healthy)
    # Step 82: idle wakeups (245c04067): parked/event-driven waits in Wi-Fi, BT UART, DP/GOP, USB, torch, RAM refill, ADC
    'package/NativeRamBlock/', 'package/PianoBluetooth/', 'package/PianoDwc3/', 'package/PianoTorch/', 'package/PianoUsbHost/',
    'package/PianoWifi/', 'tooling/k27/build-native-piano-wifi-ethernet.sh',
    # 85k2 BT1 (ec50181a2): the Bluetooth builder only adds a host test (bt_nvm_uart_unit_host) and -pthread; kext objects unchanged
    'tooling/k27/build-native-piano-bluetooth.sh',
    'package/*/tests/', 'tooling/k27/tests/', 'tooling/k27/test-',
    'tooling/k27/args-governed-defaults.txt', 'tooling/k273/tests/', 'tooling/k273/test-',
    # Step 83: the stock 95 C die trips (3d6f9e4d8) also change the host checker of the governed defaults (no KC build step reads it)
    'tooling/k27/check-args-defaults.py',
    # Host test runner only (f55fe87b9, 9e3d7d215): no KC build step reads it.
    'tooling/k27/run-a830-host-tests.py',
    # Step 84x (RAM proof variant): sol-perf-idle-threads df08eff1c (touch pacing, the shared IRQ helper, the buttons host test)
    'package/PianoTouch/', 'package/common/PianoIrq.h', 'package/PianoInput/tests/',
    # Step 85k (RAM proof): sol-fix-idle-wakeups 54a39aac6 documents the PianoInput PMIC summary IRQ default (comments + README)
    'package/PianoInput/',
    # Step 88 (12-22): sol-fix-dp-observe-p1-1222 d46a5e146 (DisplayPort observation) and the usb-return PianoDp hand-off
    'package/PianoDp/',
    # Proof C1 (12-22): the GPU/display integration and its leftover removal change the A830 host-test runner (it gates the kext
    # build, adds no KC content), the M2 sleep boot-argument tool (ESP profile, not the KC) and the PM test-image builder
    'tooling/k27/run-a830-host-tests.py', 'tooling/k273/m2-sleep-args.py', 'tooling/k27/build-pm-test-images.sh',
    # Maps line (12-23): the pin table and scheduled-early link new IOSurface imports into PianoA830 / PianoVideo (their kext
    # builders and descriptor) and move the A830 ABI host check to interface 5
    'tooling/k27/build-native-piano-a830.sh', 'tooling/k27/build-native-piano-video.sh', 'tooling/k27/check-a830-abi-host.py',
    'tooling/k27/kext/PianoVideo.json',
    # the audit's A830 ABI row reads pure Direct bundles (no Turnip ICD): KC84_ABI_NAM names the line's own bundle
    'tooling/k27/check-gpu-abi-match.py',
)
# Step 85k U1 (sol-fix-usb-log-pump): k27 0171 adds the kernel's USB log-wake producer. A KC that takes it must link a kernel built
# with it: these paths pass only with KC84_KERNEL (a daily-kernel.sh build of the same TIP, strip -S), which replaces K-beta1.
KERNEL_PATHS = ('patches/k27/0171-k27-piano-usb-console-log-wake.patch', 'tooling/k27/build-native-piano-dwc3.sh',
                # W-119: 0176 (real-time DRAM is Normal non-cacheable), kernel only
                'patches/k27/0176-k27-piano-rt-normal-non-cacheable.patch', 'patches/k27/README.md')
BETA1_SHA = '1140cdb505f24fb1c130fbd8f07bceb05d5da3122245e8aa38055c7bf3031b97'


def git(repo, *args, output=False):
    return subprocess.run(['git', '-C', str(repo), *args], check=True, text=True,
                          capture_output=output).stdout.strip() if output else None


def resolve(repo, arg):
    """Content gate, not SHA ancestry: the fixes may arrive by merge or by cherry-pick (tipcheck78.py)."""
    spec = importlib.util.spec_from_file_location('tipcheck78', Path(__file__).resolve().parent.parent / 'step78' / 'tipcheck78.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.check(repo, arg)


def check_diff(repo, tip):
    paths = git(repo, 'diff', '--name-only', BASE, tip, '--',
                'package', 'patches', 'configs', 'tooling/k27', 'tooling/k273', output=True).splitlines()
    bad = []
    for path in paths:
        ok = any(fnmatch.fnmatchcase(path, pattern) if '*' in pattern else
                 path.startswith(pattern) if pattern.endswith(('/', 'test-')) else path == pattern
                 for pattern in ALLOWED)
        if not ok and path in KERNEL_PATHS and os.environ.get('KC84_KERNEL'):
            ok = True
        if not ok:
            bad.append(path)
    if bad:
        raise SystemExit('KC-relevant paths outside the Step 84 allowlist: ' + ', '.join(bad))
    return paths


def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


ABI_NAM_DEFAULT = '/Volumes/extssd2tb/scratch/s36p29-staging/direct-metal-m207-gmem/hybrid/NativeAdrenoMetal.bundle'


def transformed(text, work_name=NEW_WORK, template_name=str(Path.home() / 'scratch' / OLD_WORK), kit=KIT_DEFAULT):
    text = text.replace(template_name, work_name).replace(OLD_WORK, NEW_WORK)
    text = text.replace('s36p65', 's36p78').replace('Step 3.6.65', 'Step 3.6.78')
    text = text.replace('cursor-swap', 'video-camera').replace(OLD_BASE, BASE)
    text = text.replace('Steps 3.6.54 and 3.6.56', 'Steps 3.6.54, 3.6.56 and 3.6.65')
    old = 'package/NativeGopDisplay/*|package/PianoDpu/*|package/include/*|\\'
    new = ('configs/userland.toml|package/NativeGopDisplay/*|package/PianoDpu/*|package/PianoFastrpc/*|package/include/*|'
           'package/PianoA830/*|package/PianoThermal/*|package/PianoVideo/*|package/PianoCdsp/*|tooling/k27/build-native-piano-thermal.sh|'
           'package/NativeRamBlock/*|package/PianoBluetooth/*|package/PianoDwc3/*|package/PianoTorch/*|package/PianoUsbHost/*|'
           'package/PianoWifi/*|tooling/k27/build-native-piano-wifi-ethernet.sh|tooling/k27/build-native-piano-bluetooth.sh|'
           'tooling/k27/args-governed-defaults.txt|tooling/k27/check-args-defaults.py|tooling/k27/run-a830-host-tests.py|'
           'package/PianoTouch/*|package/common/PianoIrq.h|package/PianoInput/*|package/PianoDp/*|'
           'tooling/k27/run-a830-host-tests.py|tooling/k273/m2-sleep-args.py|tooling/k27/build-pm-test-images.sh|'
           'tooling/k27/build-native-piano-a830.sh|tooling/k27/build-native-piano-video.sh|tooling/k27/check-a830-abi-host.py|tooling/k27/kext/PianoVideo.json|tooling/k27/check-gpu-abi-match.py|'
           + (''.join(path + '|' for path in KERNEL_PATHS) if os.environ.get('KC84_KERNEL') else '') + '\\')
    if old in text:
        text = text.replace(old, new)
    kernel_sha = os.environ.get('KC84_KERNEL_SHA256')
    if kernel_sha:
        text = text.replace(BETA1_SHA, kernel_sha)
    abi_nam = os.environ.get('KC84_ABI_NAM')
    if abi_nam:   # the line's own NativeAdrenoMetal bundle as the audit's A830 ABI reference (an ABI change: v5 since the Maps line)
        text = text.replace(ABI_NAM_DEFAULT, abi_nam)
    return text.replace(KIT_DEFAULT, kit)


def main():
    scratch = Path(os.environ.get('PIANO_SCRATCH', str(Path.home() / 'scratch')))
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tip', help='integrated Step 76 + video + camera commit')
    parser.add_argument('--repo', type=Path, default=Path.home() / 'Downloads/XiaomiPad8Pro-Ubuntu/UniXNU-piano')
    parser.add_argument('--work', type=Path, default=scratch / NEW_WORK)
    parser.add_argument('--template', type=Path, default=scratch / OLD_WORK)
    parser.add_argument('--kit', type=Path, default=Path(os.environ.get('KC78_KIT', KIT_DEFAULT)),
                        help='audited KC kit output directory (default: the extssd staging path, or KC78_KIT)')
    parser.add_argument('--prepare', action='store_true', help='copy and transform templates (still no build)')
    args = parser.parse_args()
    tip = resolve(args.repo.resolve(), args.tip)
    paths = check_diff(args.repo.resolve(), tip)
    template = args.template.resolve()
    work = args.work.resolve()
    required = [template / 'final.sh', template / 'run.sh', template / 'K-beta1.macho',
                template / 'K-beta1.origin', template / 'K-beta1.macho.sha256', template / 'private-expected.sha256']
    if not all(path.is_file() for path in required) or not (template / 'tools').is_dir():
        raise SystemExit(f'incomplete Step 65 template: {template}')
    if sha(template / 'K-beta1.macho') != BETA1_SHA:
        raise SystemExit('the beta1 standalone kernel differs from the audited Step 65 input')
    kernel = Path(os.environ['KC84_KERNEL']).resolve(strict=True) if os.environ.get('KC84_KERNEL') else None
    if kernel is not None:
        os.environ['KC84_KERNEL_SHA256'] = sha(kernel)
    tools = sorted(path for path in (template / 'tools').iterdir() if path.is_file() and path.suffix in ('.py', '.sh'))
    if not args.prepare:
        print(f'DRY KC78 TIP={tip} work={work} template={template} tools={len(tools)} KC-relevant-files={len(paths)}')
        return
    if work.exists():
        raise SystemExit(f'workspace already exists (choose a new --work): {work}')
    (work / 'tools').mkdir(parents=True)
    for source in [template / 'final.sh', template / 'run.sh', *tools]:
        data = source.read_bytes()
        try:
            text = transformed(data.decode(), str(work), str(template), str(args.kit))
        except UnicodeDecodeError:
            raise SystemExit(f'unexpected binary template: {source}') from None
        if 'kc-cursor-1217' in text or 's36p65' in text:
            raise SystemExit(f'stale Step 65 path in generated {source.name}')
        dest = work / ('tools' if source.parent.name == 'tools' else '') / source.name
        dest.write_text(text)
        dest.chmod(source.stat().st_mode & 0o777)
    # The tracked audit-kc.py carries the per-set feature audit rows; prefer it over the template copy.
    tracked_audit = Path(__file__).resolve().parent / 'audit-kc.py'
    if tracked_audit.is_file():
        source_text = tracked_audit.read_text().replace(
            "Path(os.environ.get('KC_AUDIT_WORK') or Path.home() / 'scratch' / 'kc-cursor-1217')",
            f"Path(os.environ.get('KC_AUDIT_WORK') or {str(work)!r})")
        text = transformed(source_text, str(work), str(template), str(args.kit))
        if 'kc-cursor-1217' in text or 's36p65' in text:
            raise SystemExit(f'stale Step 65 path in generated {tracked_audit.name}')
        dest = work / 'tools' / tracked_audit.name
        dest.write_text(text)
        dest.chmod(tracked_audit.stat().st_mode & 0o777)
    for name in ('K-beta1.macho', 'K-beta1.origin', 'K-beta1.macho.sha256', 'private-expected.sha256'):
        shutil.copy2(template / name, work / name)
    if kernel is not None:
        shutil.copy2(kernel, work / 'K-beta1.macho')
        (work / 'K-beta1.macho.sha256').write_text(os.environ['KC84_KERNEL_SHA256'] + '\n')
        (work / 'K-beta1.origin').write_text(f'K-beta1 replaced by KC84_KERNEL {kernel} (daily-kernel.sh at the KC tip, strip -S; '
                                             f'sha256 {os.environ["KC84_KERNEL_SHA256"]})\n')
    (work / 'logs').mkdir()
    record = {'format': 1, 'release': 'Step 3.6.78', 'source_commit': tip,
              'template': str(template), 'workspace': str(work), 'kit': str(args.kit), 'kc_relevant_files': paths,
              'standalone_kernel_sha256': sha(work / 'K-beta1.macho'), 'prepared_only': True}
    (work / 'PREPARED.json').write_text(json.dumps(record, indent=2, sort_keys=True) + '\n')
    print(f'PREPARED KC78 {work} at {tip}; next: bash {work / "final.sh"} {tip}')


if __name__ == '__main__':
    main()
