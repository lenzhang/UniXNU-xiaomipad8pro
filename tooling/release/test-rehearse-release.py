#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Self-tests and historical regression mutation proofs for tooling/release/rehearse-release.py (W-397)."""
import gzip
import hashlib
import importlib.machinery
import importlib.util
import io
import json
import lzma
from pathlib import Path
import plistlib
import runpy
import shutil
import struct
import sys
import tarfile
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]


def load_module(name, relative):
    loader = importlib.machinery.SourceFileLoader(name, str(REPO / relative))
    module = importlib.util.module_from_spec(importlib.util.spec_from_loader(name, loader))
    loader.exec_module(module)
    return module


rehearse_mod = load_module('rehearse_release', 'tooling/release/rehearse-release.py')
maint_mod = load_module('pack_maint_release_sim_test', 'tooling/release/pack-maint-release.py')
gpu_abi_mod = load_module('check_gpu_abi_match_sim_test', 'tooling/k27/check-gpu-abi-match.py')
picker_mod = load_module('picker_assets_sim_test', 'tooling/bootmenu/picker_assets.py')
uefi_test_mod = load_module('test_uefi_recipe_sim_test', 'tooling/firmware/test-uefi-recipe.py')

sys.path[:0] = [
    str(REPO / 'tooling/installer/tests'),
    str(REPO / 'tooling/installer'),
    str(REPO / 'tooling/build/support'),
    str(REPO / 'tooling/adt'),
]
import boot_args  # noqa: E402
import device_tree  # noqa: E402
import guard  # noqa: E402
import prebuilt  # noqa: E402
import test_board_files  # noqa: E402
from test_boot_image import selector as make_selector, v4  # noqa: E402
import userland_seed  # noqa: E402

BOARD = runpy.run_path(str(REPO / 'tooling/build/board.py'))
BUILD_ENV = runpy.run_path(str(REPO / 'tooling/installer/build-environment'))
BOOT_HOOK = runpy.run_path(str(REPO / 'tooling/installer/boot-hook.py'))
HOST_INSTALL = REPO / 'tooling/release/host-install'

RUNTIME_REPO_PATHS = tuple(s for s in BUILD_ENV['SOURCES'] if s != 'VERSION')


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def make_macho(filetype=2, tail=b''):
    """Minimal valid 64-bit ARM64 Mach-O with LC_SEGMENT_64 and an empty LC_SYMTAB."""
    sect = struct.pack('<16s16sQQIIIIIIII', b'__text', b'__TEXT', 0xFFFFFE0007004000, 16, 4096, 2, 0, 0, 0, 0, 0, 0)
    seg = struct.pack('<II16sQQQQiiii', 0x19, 72 + 80, b'__TEXT', 0xFFFFFE0007004000, 0x4000, 0, 0x4000, 5, 5, 1, 0)
    symtab = struct.pack('<6I', 0x2, 24, 4096, 0, 4096, 4)
    hdr = struct.pack('<8I', 0xFEEDFACF, 0x0100000C, 0, filetype, 2, len(seg) + len(sect) + len(symtab), 0, 0)
    body = (hdr + seg + sect + symtab).ljust(4100, b'\0')
    return body + tail


def make_signed_macho(identifier, platform=0, tail=b''):
    """Signed 64-bit ARM64 Mach-O carrying a SHA-256 CodeDirectory (hash_type=2)."""
    cd = bytearray(48) + identifier.encode('ascii') + b'\0' + bytes(32)
    struct.pack_into('>III', cd, 0, guard.CS_DIRECTORY, len(cd), 0x20100)
    struct.pack_into('>I', cd, 16, 48 + len(identifier) + 1)
    struct.pack_into('>I', cd, 20, 48)
    struct.pack_into('>I', cd, 28, 1)
    cd[36] = 32
    cd[37] = 2  # SHA-256
    cd[38] = platform
    cd[39] = 12
    blob = struct.pack('>5I', 0xFADE0CC0, 20 + len(cd), 1, 0, 20) + bytes(cd)
    load = struct.pack('<4I', 0x1D, 16, 64, len(blob))
    head = (struct.pack('<8I', 0xFEEDFACF, 0x0100000C, 0, 2, 1, 16, 0, 0) + load).ljust(64, b'\0')
    return head + blob + (b'\0' + tail if tail else b'')


def make_arm64_elf():
    """Minimal 64-bit little-endian ARM64 ELF header (e_machine = EM_AARCH64 = 183)."""
    hdr = bytearray(64)
    hdr[:6] = b'\x7fELF\x02\x01'
    hdr[6] = 1
    struct.pack_into('<HHIQQQIHHHHHH', hdr, 16, 2, 183, 1, 0x400000, 0, 0, 0, 64, 56, 0, 64, 0, 0)
    return bytes(hdr)


def make_adt_with_sip0(sip_value=0x3, internal_unit=False):
    raw = test_board_files.release_tree()
    root, chosen = device_tree._load(raw)
    asmb = device_tree.child(chosen, 'asmb')
    if asmb is None:
        asmb = [[['name', 5, b'asmb\0', None]], []]
        chosen[1].append(asmb)
    device_tree.put(asmb, 'lp-sip0', int(sip_value).to_bytes(8, 'little'))
    if internal_unit:
        device_tree.put(chosen, 'internal-use-only-unit', (1).to_bytes(4, 'little'))
    return device_tree.blank(boot_args.serialize(root))


def make_userland_package(
    tar_path,
    version='1.2.0',
    include_retired_app=False,
    corrupt_sums=False,
    omit_esp_fat=False,
    broken_fd9_lock=False,
    omit_v130_units=False,
    feature_flags=False,
):
    """Build a synthetic userland-update.tar with camera sysext pre-trust, static wallpaper, piano-update, and v1.3.0 units."""
    import shlex
    cam_ext_id = 'com.unixnu.PianoCamera.Extension'
    cam_ext_info = plistlib.dumps({
        'CFBundleIdentifier': cam_ext_id,
        'CFBundleShortVersionString': version,
        'CFBundleVersion': '130',
        'CMIOExtension': {'CMIOExtensionMachServiceName': f'{cam_ext_id}.service'},
    })
    staged_entries = [
        ('piano-camera-activate', 'files/piano-camera-activate', '/usr/local/libexec/piano-camera-activate', '0755',
         make_signed_macho('com.unixnu.piano-camera-activate')),
        ('piano-camera-apps', 'files/PianoCamera', '/Applications/PianoCamera.app/Contents/MacOS/PianoCamera', '0755',
         make_signed_macho('com.unixnu.PianoCamera')),
        ('piano-camera-apps', 'files/PianoCamera-Info.plist', '/Applications/PianoCamera.app/Contents/Info.plist', '0644',
         plistlib.dumps({'CFBundleIdentifier': 'com.unixnu.PianoCamera'})),
        ('piano-camera-apps', 'files/AppIcon.icns', '/Applications/PianoCamera.app/Contents/Resources/AppIcon.icns', '0644',
         b'icns\x00\x00\x00\x08'),
        ('piano-camera-apps', 'files/Ext-Info.plist',
         f'/Applications/PianoCamera.app/Contents/Library/SystemExtensions/{cam_ext_id}.systemextension/Contents/Info.plist',
         '0644', cam_ext_info),
        ('piano-camera-apps', 'files/Ext-Bin',
         f'/Applications/PianoCamera.app/Contents/Library/SystemExtensions/{cam_ext_id}.systemextension/Contents/MacOS/{cam_ext_id}',
         '0755', make_signed_macho(cam_ext_id)),
        ('piano-monitor-app', 'files/piano-monitor-app/Resources/VERSION',
         '/Applications/PianoMonitor.app/Contents/Resources/VERSION', '0644',
         f'{version}\n'.encode('utf-8')),
        ('piano-still-wallpaper', 'files/piano-still-wallpaper', '/usr/local/libexec/piano-still-wallpaper', '0755',
         b'#!/bin/sh\nexit 0\n'),
        ('piano-still-wallpaper', 'files/piano-wallpaper-sync', '/usr/local/libexec/piano-wallpaper-sync', '0755',
         make_signed_macho('com.unixnu.piano-wallpaper-sync')),
        ('piano-diskarbitration', 'files/piano-diskarbitration/com.apple.DiskArbitration.diskarbitrationd.plist',
         '/Library/Preferences/SystemConfiguration/com.apple.DiskArbitration.diskarbitrationd.plist', '0644',
         plistlib.dumps({'DADisableUnreadableNotification': True})),
        ('piano-update', 'files/piano-update/piano-update',
         '/usr/local/bin/piano-update', '0755',
         (REPO / 'tooling/update/piano-update.sh').read_bytes()),
        ('piano-update', 'files/piano-update/stage_system.py',
         '/usr/local/libexec/piano-update/stage_system.py', '0644',
         (REPO / 'tooling/update/stage_system.py').read_bytes()),
        ('piano-update', 'files/piano-update/python3', '/usr/local/libexec/piano-update/python/bin/python3', '0755',
         f'#!/bin/sh\nexec {shlex.quote(sys.executable)} "$@"\n'.encode()),
    ]
    if not omit_v130_units and rehearse_mod._version_tuple(version) >= (1, 3, 0):
        staged_entries.extend([
            ('piano-unlock', 'files/piano-unlock/piano-unlockd', '/usr/local/libexec/piano-unlockd', '0755',
             make_signed_macho('com.unixnu.piano-unlockd')),
            ('piano-unlock', 'files/piano-unlock/piano-unlock-ctl', '/usr/local/bin/piano-unlock-ctl', '0755',
             make_signed_macho('com.unixnu.piano-unlock-ctl')),
            ('piano-unlock', 'files/piano-unlock/PianoUnlock',
             '/Library/Security/SecurityAgentPlugins/PianoUnlock.bundle/Contents/MacOS/PianoUnlock', '0755',
             make_signed_macho('com.unixnu.PianoUnlock')),
            ('piano-sleepd', 'files/piano-sleepd/piano-sleepd', '/usr/local/libexec/piano-sleepd', '0755',
             make_signed_macho('com.unixnu.piano-sleepd')),
            ('piano-sleepd', 'files/piano-sleepd/com.unixnu.piano-sleepd.plist',
             '/private/var/ngpu/app-library/LaunchDaemons/com.unixnu.piano-sleepd.plist', '0644',
             plistlib.dumps({'Label': 'com.unixnu.piano-sleepd', 'ProgramArguments': ['/usr/local/libexec/piano-sleepd']})),
        ])
    if feature_flags:       # what v1.2.1 to v1.3.7 installed
        staged_entries.append((
            'piano-diskarbitration', 'files/piano-diskarbitration/FSKit.plist', '/Library/Preferences/FeatureFlags/Domain/FSKit.plist',
            '0644', plistlib.dumps({'msdosUseFSKitModule': {'Enabled': False}}),
        ))
    if not omit_esp_fat:
        staged_entries.append((
            'piano-update', 'files/piano-update/piano-esp-fat',
            '/usr/local/libexec/piano-update/piano-esp-fat', '0755',
            make_signed_macho('piano-esp-fat'),
        ))
    if include_retired_app:
        staged_entries.extend([
            ('piano-legacy', 'files/PianoTabletSettings',
             '/Applications/PianoTabletSettings.app/Contents/MacOS/PianoTabletSettings',
             '0755', b'retired'),
            ('piano-tablet-settings-pane', 'files/piano-tablet-settings-pane/PianoTablet',
             '/Library/PreferencePanes/PianoTablet.prefPane/Contents/MacOS/PianoTablet',
             '0755', b'retired'),
        ])

    if broken_fd9_lock:
        install_body = b'#!/bin/sh\n/usr/local/bin/piano-update housekeeping --delayed >/dev/null 2>&1 &\nexit 0\n'
    else:
        install_body = (
            b'#!/bin/sh\n'
            b'set -eu\n'
            b'MODE=${1:---boot}\n'
            b'[ "$MODE" = "--check-retirements" ] && exit 0\n'
            b'R=${PIANO_USERLAND_ROOT:-}\n'
            b'HERE=$(cd "$(dirname "$0")" && pwd)\n'
            b'S=${PIANO_USERLAND_STAGE:-$HERE}\n'
            b'while IFS=$(printf "\\t") read -r unit kind on mode _o _g _sha staged dest _lbl; do\n'
            b'  case "$unit" in ""|"#"*) continue ;; esac\n'
            b'  [ "$on" = "1" ] && [ "$kind" = "file" ] || continue\n'
            b'  mkdir -p "$(dirname "$R$dest")"\n'
            b'  cp -f "$S/$staged" "$R$dest"\n'
            b'  chmod "$mode" "$R$dest"\n'
            b'done < "$S/manifest.tsv"\n'
            b'if [ -z "$R" ] && [ "$MODE" = "--live" ] && [ -x /usr/local/bin/piano-update ]; then\n'
            b'  (trap - TERM HUP INT; exec 9>&-; exec /usr/local/bin/piano-update housekeeping --delayed) >/dev/null 2>&1 &\n'
            b'fi\n'
            b'exit 0\n'
        )
    members = {'install.sh': (install_body, 0o755)}
    tsv_lines = ['# unit\tkind\ton\tmode\towner\tgroup\tsha256\tstaged\tdest\tlabel']
    for unit, staged, dest, mode_str, data in staged_entries:
        members[staged] = (data, int(mode_str, 8))
        tsv_lines.append(f'{unit}\tfile\t1\t{mode_str}\troot\twheel\t{sha256_bytes(data)}\t{staged}\t{dest}\t-')
    manifest_bytes = ('\n'.join(tsv_lines) + '\n').encode('utf-8')
    members['manifest.tsv'] = (manifest_bytes, 0o644)

    sums_lines = []
    for name in sorted(members):
        digest = '0' * 64 if (corrupt_sums and name == 'manifest.tsv') else sha256_bytes(members[name][0])
        sums_lines.append(f'{digest}  {name}')
    members['SHA256SUMS'] = (('\n'.join(sums_lines) + '\n').encode('utf-8'), 0o644)

    stage_mod = runpy.run_path(str(REPO / 'tooling/userland/stage.py'))
    archive_bytes = stage_mod['deterministic_tar'](members, 'userland')
    Path(tar_path).write_bytes(archive_bytes)
    apply_text = stage_mod['APPLY'].format(
        staging=shlex.quote('/private/var/piano/userland'),
        tar_sha=sha256_bytes(archive_bytes),
    )
    return Path(tar_path), apply_text.encode('utf-8')


class SyntheticReleaseFactory:
    """Builds complete, fast synthetic DIST_DIR trees once per test suite and clones/mutates them in milliseconds."""

    def __init__(self, work_root):
        self.work_root = Path(work_root)
        self.work_root.mkdir(parents=True, exist_ok=True)
        self._prepare_shared_assets()

    def _prepare_shared_assets(self):
        self.uefi_dir = self.work_root / 'shared-uefi'
        self.uefi_dir.mkdir()
        sources_root = self.work_root / 'uefi-sources'
        uefi_test_mod.checkouts(sources_root)
        modules = uefi_test_mod.modules()
        sprites = picker_mod.sprite_arrays(picker_mod.PUBLIC.read_text())
        modules['UniXNU'] += b'picker: bundled sprites\0' + b''.join(part for tile in sprites.values() for part in tile.values())
        encoder = maint_mod.uefi_recipe.compile_encoder(self.work_root)
        uefi_img = v4(uefi_test_mod.firmware(encoder, modules))
        with uefi_test_mod.pinned():
            maint_mod.uefi_recipe.write(
                self.uefi_dir,
                uefi_img,
                {name: sources_root / name for name in maint_mod.uefi_recipe.SOURCES},
                encoder,
                uefi_test_mod.stock(self.work_root / 'uefi-stock'),
            )

        self.src_template = self.work_root / 'src-template'
        for rel in RUNTIME_REPO_PATHS:
            src = REPO / rel
            dst = self.src_template / rel
            if src.is_file():
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(src, dst)
            elif src.is_dir():
                shutil.copytree(
                    src,
                    dst,
                    ignore=shutil.ignore_patterns('__pycache__', '*.pyc', 'tests', 'test_*.py', 'test-*.py'),
                    dirs_exist_ok=True,
                )
        proj_id = self.src_template / 'tooling/build/project_identity.py'
        if proj_id.is_file():
            proj_id.write_text(proj_id.read_text().replace("'$Format:%H$'", "'" + 'a' * 40 + "'"))

        self.kernel_raw = b'Linux version 7.4.0-rc2-piano-sim (builder@build) #1 SMP PREEMPT\n' + bytes(2048)
        self.kernel_gz = gzip.compress(self.kernel_raw, compresslevel=1, mtime=0)
        self.dtb_raw = b'\xd0\x0d\xfe\xed' + bytes(252)

    def build_dist(
        self,
        dest_dir,
        version='1.2.0',
        installer_json_version=None,
        touch_extra=b'BOE panel: Y reversed\0CSOT panel: Y reversed\0',
        ufs_extra=b'UFS 4.0 EFI\0UFS 4.0 Shared\0Physical Interconnect Location\0Internal\0',
        sip0=0x3,
        internal_unit=False,
        kernel_tail=rehearse_mod.LAUNCHD_CACHE_MARK + b' 0x%llx\0',
        include_retired_app=False,
        corrupt_userland_sums=False,
        tamper_embedded_sums=False,
        omit_modules=(),
        omit_esp_fat=False,
        broken_fd9_lock=False,
        omit_v130_units=False,
        feature_flags=False,
    ):
        dist = Path(dest_dir)
        shutil.rmtree(dist, ignore_errors=True)
        dist.mkdir(parents=True)
        stage = Path(tempfile.mkdtemp(dir=self.work_root, prefix=f'stage-{version}-'))
        try:
            # 1) kernel & kexts
            (stage / 'kernel').mkdir(parents=True)
            (stage / prebuilt.KERNEL).write_bytes(make_macho(2, tail=kernel_tail))
            (stage / prebuilt.RECORD).write_text(json.dumps({'version': version}) + '\n')

            fw_units = {}
            for group in BOARD['GROUPS'].values():
                for row in group.get('firmware', ()):
                    fw_units.setdefault(row['module'], []).append(row)
                for mod_name in group['modules']:
                    if mod_name not in BOARD['MODULES']:
                        continue
                    kdir = stage / 'native-kexts' / mod_name
                    kdir.mkdir(parents=True, exist_ok=True)
                    if mod_name == 'PianoTouch':
                        tail = touch_extra
                    elif mod_name == 'NativeUfs':
                        tail = ufs_extra
                    else:
                        tail = mod_name.encode()
                    objs = [f'{mod_name}.o']
                    (kdir / f'{mod_name}.o').write_bytes(make_macho(1, tail=tail))
                    for row in fw_units.get(mod_name, ()):
                        oname = row['unit'] + '.o'
                        if oname not in objs:
                            objs.append(oname)
                        maint_mod.data_object.write(
                            kdir / oname,
                            maint_mod.data_object.images([(dict(row, align=3), b'', 'none')]),
                        )
                    (kdir / 'objects.json').write_text(json.dumps(objs, indent=1) + '\n')

            # 2) setup & userland
            live_dir = stage / 'live'
            live_dir.mkdir()
            pkg_path, apply_bytes = make_userland_package(
                live_dir / userland_seed.PACKAGE,
                version=version,
                include_retired_app=include_retired_app,
                corrupt_sums=corrupt_userland_sums,
                omit_esp_fat=omit_esp_fat,
                broken_fd9_lock=broken_fd9_lock,
                omit_v130_units=omit_v130_units,
                feature_flags=feature_flags,
            )
            (live_dir / userland_seed.APPLY).write_bytes(apply_bytes)

            sel_path = stage / 'selector.bin'
            sel_path.write_bytes(make_selector())
            adt_path = stage / 'kernel.adt'
            adt_path.write_bytes(make_adt_with_sip0(sip0, internal_unit))
            if not corrupt_userland_sums:
                maint_mod.release_files.stage(stage, sel_path, self.uefi_dir, adt_path, live_dir)
            else:
                sdir = stage / 'setup'
                sdir.mkdir(parents=True)
                for fn in maint_mod.release_files.RECIPE:
                    shutil.copyfile(self.uefi_dir / fn, sdir / fn)
                shutil.copyfile(sel_path, sdir / 'selector.bin')
                shutil.copyfile(adt_path, sdir / 'kernel.adt')
                shutil.copyfile(pkg_path, sdir / userland_seed.PACKAGE)
                (sdir / userland_seed.APPLY).write_bytes(apply_bytes)

            udir = stage / 'userland'
            bdir = udir / 'NativeAdrenoMetal6.bundle/Contents'
            (bdir / 'MacOS').mkdir(parents=True)
            (bdir / 'Info.plist').write_bytes(b'<plist version="1.0"><dict/></plist>\n')
            (bdir / 'MacOS/NativeAdrenoMetal').write_bytes(
                make_signed_macho('com.unixnu.NativeAdrenoMetal6', tail=b'piano-a830-uc-abi=6\0piano-a830-needs-scanout=1\0')
            )
            (bdir / 'MacOS/libpiano_a830_direct.dylib').write_bytes(
                make_signed_macho('com.unixnu.a830.direct', tail=b'piano-a830-uc-abi=6\0')
            )
            shutil.copyfile(pkg_path, udir / userland_seed.PACKAGE)
            (udir / userland_seed.APPLY).write_bytes(apply_bytes)

            for role in prebuilt.ARCHIVE_NAMES:
                items = prebuilt._collect_dir_items(stage / prebuilt.FOLDERS[role], prebuilt.FOLDERS[role])
                tar_tmp = stage / f'{role}.tar'
                prebuilt._write_deterministic_tar(tar_tmp, items)
                prebuilt._zstd('-1', '-f', tar_tmp, '-o', dist / prebuilt.ARCHIVE_NAMES[role])

            manifest = dict(
                format=prebuilt.MANIFEST_FORMAT,
                version=version,
                commit='a' * 40,
                os_profile=BOARD['CONFIG']['board']['os_profile'],
                archives={
                    role: dict(
                        filename=fname,
                        bytes=(dist / fname).stat().st_size,
                        sha256=rehearse_mod.sha256_file(dist / fname),
                    )
                    for role, fname in prebuilt.ARCHIVE_NAMES.items()
                },
            )
            (dist / prebuilt.MANIFEST_NAME).write_text(json.dumps(manifest, indent=2, sort_keys=True) + '\n')
            sums_before_inst = prebuilt.write_sums(dist).read_bytes()

            # 3) Build installer.img initramfs
            iroot = stage / 'initramfs-root'
            for d in ('bin', 'etc', 'lib/modules', 'opt/piano/ui', 'opt/piano/src'):
                (iroot / d).mkdir(parents=True, exist_ok=True)
            shutil.copytree(self.src_template, iroot / 'opt/piano/src', dirs_exist_ok=True)
            (iroot / 'opt/piano/src/VERSION').write_text(version + '\n')
            shutil.copy2(REPO / 'tooling/installer/init', iroot / 'init')
            shutil.copy2(REPO / 'tooling/installer/piano-self-image', iroot / 'bin/piano-self-image')
            for tool_name in ('installer-server', 'installer-device', 'piano-net', 'installer-mark'):
                p = iroot / 'bin' / tool_name
                p.write_bytes(b'#!/bin/sh\nexit 0\n')
                p.chmod(0o755)
            ui_bin = iroot / 'opt/piano/ui/piano-installer-ui'
            ui_bin.write_bytes(make_arm64_elf())
            ui_bin.chmod(0o755)

            storage_kos = ('dm-mod.ko', 'erofs.ko')
            other_kos = tuple(m for m in rehearse_mod.MANDATORY_MODULES if m not in (*storage_kos, 'apfs.ko'))
            for ko in rehearse_mod.MANDATORY_MODULES:
                if ko not in omit_modules:
                    (iroot / 'lib/modules' / ko).write_bytes(b'\x7fELF-ko-' + ko.encode())
            (iroot / 'etc/piano-modules-storage').write_text(
                ''.join(f'/lib/modules/{k}\n' for k in storage_kos if k not in omit_modules)
            )
            (iroot / 'etc/piano-modules').write_text(
                ''.join(f'/lib/modules/{k}\n' for k in other_kos if k not in omit_modules)
            )

            embedded_sums = sums_before_inst
            if tamper_embedded_sums:
                embedded_sums = sums_before_inst.replace(b'piano-prebuilt-kernel', b'tampered-prebuilt-kern')
            (iroot / 'opt/piano/prebuilt.sha256').write_bytes(embedded_sums)

            archive_sizes = {row['filename']: row['bytes'] for row in manifest['archives'].values()}
            (iroot / 'opt/piano/release.json').write_text(json.dumps(dict(
                version=version,
                macos='27.3.1 (26C91)',
                archive_sizes=archive_sizes,
                assets=f'{prebuilt.DEFAULT_RELEASE_BASE}/v{version}',
            )) + '\n')

            meta_ver = installer_json_version or version
            (iroot / 'etc/piano-installer.json').write_text(json.dumps(dict(
                version=meta_ver,
                url=f'{prebuilt.DEFAULT_RELEASE_BASE}/v{meta_ver}/installer.img',
                kernel_sha256=sha256_bytes(self.kernel_raw),
                dtb_sha256=sha256_bytes(self.dtb_raw),
                kernel_release='7.4.0-rc2-piano-sim',
            ), indent=2) + '\n')

            cpio_path = stage / 'initramfs.cpio'
            BUILD_ENV['newc'](iroot, cpio_path)
            ramdisk = lzma.compress(cpio_path.read_bytes(), format=lzma.FORMAT_XZ, check=lzma.CHECK_CRC32, preset=0)
            initrd_sha = sha256_bytes(ramdisk)
            cmdline = (
                'rdinit=/init piano.installer=1 console=tty0 fbcon=map:1 vt.global_cursor_default=0 panic=10 log_buf_len=2M '
                f'cpuidle.off=1 deferred_probe_timeout=-1 piano.initrd_sha256={initrd_sha}'
            ).encode('ascii')
            boot_img = BOOT_HOOK['write_v2_boot'](
                self.kernel_gz, ramdisk, self.dtb_raw, cmdline, 0, BUILD_ENV['ADDRESSES']
            )
            (dist / prebuilt.INSTALLER_NAME).write_bytes(boot_img)
            prebuilt.write_sums(dist)

            for name, mode in (('install.sh', 0o755), ('install.cmd', 0o644)):
                dst = dist / name
                shutil.copyfile(HOST_INSTALL / name, dst)
                dst.chmod(mode)
        finally:
            shutil.rmtree(stage, ignore_errors=True)
        return dist


class RehearseReleaseTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory(prefix='piano-rehearse-test-')
        cls.addClassCleanup(tmp.cleanup)
        cls.base = Path(tmp.name).resolve()
        cls.factory = SyntheticReleaseFactory(cls.base / 'factory')
        cls.clean_prev = cls.factory.build_dist(cls.base / 'prev-v1.0.0', version='1.0.0')
        cls.clean_dist = cls.factory.build_dist(cls.base / 'dist-v1.2.0', version='1.2.0')
        cls.kc_v6 = cls.base / 'kc-v6.bin'
        cls.kc_v6.write_bytes(gpu_abi_mod.named_kc_bytes(6, b'native-adreno-scanout\0'))

    def clone_dist(self, name):
        dst = self.base / name
        shutil.rmtree(dst, ignore_errors=True)
        shutil.copytree(self.clean_dist, dst)
        return dst

    def test_01_clean_release_passes_all_gates_and_all_10_simulations(self):
        report = rehearse_mod.rehearse(self.clean_dist, self.clean_prev, self.kc_v6, strict_zero_proxy=True)
        self.assertTrue(report['ok'], json.dumps(report, indent=2))
        self.assertEqual(report['part_a_subchecks'], 12)
        self.assertEqual([g['id'] for g in report['part_a']], ['G1', 'G2', 'G3', 'G4', 'G5', 'G6', 'G7'])
        self.assertTrue(all(g['ok'] for g in report['part_a']))
        self.assertEqual([s['id'] for s in report['part_b']], ['Sim1', 'Sim2', 'Sim3', 'Sim4', 'Sim5', 'Sim6', 'Sim7', 'Sim8', 'Sim9', 'Sim10'])
        self.assertTrue(all(s['ok'] for s in report['part_b']))
        self.assertEqual(report['zero_proxy_gaps'], [])

    def test_02_mutation_stale_piano_installer_json_fails_both_g1_and_sim4(self):
        """Historical W-395 regression: stale /etc/piano-installer.json version '1.0.0' inside 1.2.0 installer.img
        MUST FAIL both Part A Gate G1 AND Part B Sim 4 (Pass-2 re-download / version mismatch)."""
        stale_dist = self.factory.build_dist(
            self.base / 'mut-stale-installer-json',
            version='1.2.0',
            installer_json_version='1.0.0',
        )
        report = rehearse_mod.rehearse(stale_dist, self.clean_prev, self.kc_v6)
        self.assertFalse(report['ok'])
        by_gate = {g['id']: g for g in report['part_a']}
        by_sim = {s['id']: s for s in report['part_b']}
        self.assertFalse(by_gate['G1']['ok'], f'G1 unexpectedly passed: {by_gate["G1"]}')
        self.assertTrue(any('piano-installer.json' in p for p in by_gate['G1']['problems']))
        self.assertFalse(by_sim['Sim4']['ok'], f'Sim4 unexpectedly passed: {by_sim["Sim4"]}')

    def test_03_mutation_mismatched_prebuilt_sha256_fails_g1(self):
        """Mismatched /opt/piano/prebuilt.sha256 inside installer.img MUST FAIL Gate G1."""
        bad_sums_dist = self.factory.build_dist(
            self.base / 'mut-bad-prebuilt-sums',
            version='1.2.0',
            tamper_embedded_sums=True,
        )
        with tempfile.TemporaryDirectory(dir=self.base) as tmp:
            rel = rehearse_mod.UnpackedRelease(bad_sums_dist, tmp, load_archives=False)
            _, problems = rehearse_mod.gate_g1_initramfs_metadata(rel)
        self.assertTrue(any('/opt/piano/prebuilt.sha256' in p for p in problems), problems)

    def test_04_mutation_missing_xiaomi_mca_ko_and_broken_launchers_fail_g2_and_g6(self):
        """Missing xiaomi_mca.ko MUST FAIL G2; broken install.sh syntax or blind set_active a MUST FAIL G6."""
        no_mca_dist = self.factory.build_dist(
            self.base / 'mut-no-mca',
            version='1.2.0',
            omit_modules=('xiaomi_mca.ko',),
        )
        (no_mca_dist / 'install.sh').write_text('#!/bin/sh\nif [ 1 -eq 1 ]; then\n')  # missing fi
        (no_mca_dist / 'install.sh').chmod(0o755)
        raw_cmd = (no_mca_dist / 'install.cmd').read_bytes()
        (no_mca_dist / 'install.cmd').write_bytes(raw_cmd + b'\r\nfastboot set_active a\r\n')

        with tempfile.TemporaryDirectory(dir=self.base) as tmp:
            rel = rehearse_mod.UnpackedRelease(no_mca_dist, tmp, load_archives=False)
            _, g2_problems = rehearse_mod.gate_g2_runtime_tools_and_modules(rel)
            _, g6_problems = rehearse_mod.gate_g6_host_launchers(rel)
        self.assertTrue(any('xiaomi_mca.ko' in p for p in g2_problems), g2_problems)
        self.assertTrue(any('install.sh' in p for p in g6_problems), g6_problems)
        self.assertTrue(any('set_active a' in p for p in g6_problems), g6_problems)

    def test_05_mutation_pii_leak_in_archive_fails_g7(self):
        """PII / builder home path or LAN IP inside a release file MUST FAIL Gate G7."""
        pii_dist = self.clone_dist('mut-pii')
        # Inject builder home path + LAN address into a standalone pack in DIST_DIR
        leak_tar = pii_dist / 'directinfer-1.0.0-arm64e.tar.gz'
        leak_payload = b'builder=/home/' + b'secretbuilder/work\nendpoint=192.168.' + b'77.88\n'
        with tarfile.open(leak_tar, 'w:gz') as tar:
            info = tarfile.TarInfo('fastrpc/leak.txt')
            info.size = len(leak_payload)
            tar.addfile(info, io.BytesIO(leak_payload))
        with tempfile.TemporaryDirectory(dir=self.base) as tmp:
            rel = rehearse_mod.UnpackedRelease(pii_dist, tmp, load_archives=False)
            _, g7_problems = rehearse_mod.gate_g7_privacy_and_blob_guard(rel)
        self.assertTrue(g7_problems, 'Expected G7 to flag PII leak')
        self.assertTrue(any('home path' in p or 'LAN address' in p for p in g7_problems), g7_problems)

    def test_06_mutation_touch_residue_gpu_abi_and_retired_app_fail_g3_g4_g5(self):
        """PIANO_TOUCH_INVERT_Y residue fails G3; KC ABI v5 mismatch fails G4; retired app & lp-sip0=0 fail G5."""
        mut_dist = self.factory.build_dist(
            self.base / 'mut-g3-g4-g5',
            version='1.2.0',
            touch_extra=b'this unit: as processor Y (PIANO_TOUCH_INVERT_Y=0 at build)\0',
            ufs_extra=b'UFS EFI\0UFS Shared\0',
            sip0=0x0,
            include_retired_app=True,
            omit_esp_fat=True,
            broken_fd9_lock=True,
            feature_flags=True,
        )
        kc_v5 = self.base / 'kc-v5.bin'
        kc_v5.write_bytes(gpu_abi_mod.named_kc_bytes(5, b'native-adreno-scanout\0'))
        with tempfile.TemporaryDirectory(dir=self.base) as tmp:
            rel = rehearse_mod.UnpackedRelease(mut_dist, tmp, load_archives=True)
            _, g3_problems = rehearse_mod.gate_g3_touch_y_inversion(rel)
            _, g4_problems = rehearse_mod.gate_g4_cross_kext_and_gpu_abi(rel, kc_path=kc_v5)
            _, g5_problems = rehearse_mod.gate_g5_userland_camera_wallpaper_sip(rel)
        self.assertTrue(any('PIANO_TOUCH_INVERT_Y' in p for p in g3_problems), g3_problems)
        self.assertTrue(any('check-gpu-abi-match' in p for p in g4_problems), g4_problems)
        self.assertTrue(any('PianoTabletSettings.app' in p for p in g5_problems), g5_problems)
        self.assertTrue(any('PianoTablet.prefPane' in p for p in g5_problems), g5_problems)
        self.assertTrue(any('piano-esp-fat' in p for p in g5_problems), g5_problems)
        self.assertTrue(any('exec 9>&-' in p for p in g5_problems), g5_problems)
        self.assertTrue(any('FeatureFlags/Domain/FSKit.plist is staged' in p for p in g5_problems), g5_problems)
        self.assertTrue(any('UFS 4.0 EFI' in p for p in g5_problems), g5_problems)
        self.assertTrue(any('lp-sip0' in p for p in g5_problems), g5_problems)

    def test_06b_an_apple_internal_system_fails_g5(self):
        """The device tree of v1.0.0 to v1.3.7 fails G5, and so does a kernel that still needs it (W-530)."""
        rows = (
            (dict(), ()),
            (dict(sip0=0x13, internal_unit=True), ('lp-sip0=0x13', 'internal-use-only-unit')),
            (dict(sip0=0x13), ('lp-sip0=0x13',)),
            (dict(internal_unit=True), ('internal-use-only-unit',)),
            (dict(sip0=0x2), ('lp-sip0=0x2',)),
            (dict(kernel_tail=b''), ('without patches/k27-full-volume 0002',)),
        )
        for index, (change, wanted) in enumerate(rows):
            with self.subTest(change), tempfile.TemporaryDirectory(dir=self.base) as tmp:
                dist = self.factory.build_dist(self.base / f'sip-{index}', version='1.2.0', **change)
                _, problems = rehearse_mod.gate_g5_userland_camera_wallpaper_sip(rehearse_mod.UnpackedRelease(dist, tmp, load_archives=True))
                ours = [p for p in problems if 'W-530' in p]
                self.assertEqual(len(ours), len(wanted), problems)
                for text, problem in zip(wanted, ours):
                    self.assertIn(text, problem)

    def test_07_sim8_cross_version_v121_to_current_raw_fat32_and_bundles_gate(self):
        """Sim8 must verify the 1.2.1 -> VERSION raw-FAT32 upgrade (no Shared, mount_msdos disabled), and G5/Sim8/G6 must
        fail when v1.3.0 units or per-OS .zip host bundles are missing or mismatched."""
        version = (REPO / 'VERSION').read_text().strip()   # the bundles carry this tree's installer
        prev_121 = self.factory.build_dist(self.base / 'prev-v1.2.1', version='1.2.1')
        dist_now = self.factory.build_dist(self.base / 'dist-current', version=version)

        phb = load_module('pack_host_bundles_sim8_test', 'tooling/release/pack-host-bundles.py')
        bundles_dir = self.base / 'bundles-current'
        phb.build_host_bundles(
            dist=dist_now,
            output_dir=bundles_dir,
            version=version,
            include_uefi=False,
            include_packs=False,
            allow_network=False,
        )

        report = rehearse_mod.rehearse(
            dist_now, prev_121, self.kc_v6,
            strict_zero_proxy=True,
            bundles_dir=bundles_dir,
        )
        self.assertTrue(report['ok'], json.dumps(report, indent=2))
        by_sim = {s['id']: s for s in report['part_b']}
        self.assertTrue(by_sim['Sim8']['ok'], by_sim['Sim8'])

        # Mutation 1: missing v1.3.0 units (piano-unlockd / piano-sleepd) must fail G5 on the current version
        bad_130 = self.factory.build_dist(self.base / 'mut-current-no-units', version=version, omit_v130_units=True)
        with tempfile.TemporaryDirectory(dir=self.base) as tmp:
            rel_bad = rehearse_mod.UnpackedRelease(bad_130, tmp, load_archives=True)
            _, g5_bad = rehearse_mod.gate_g5_userland_camera_wallpaper_sip(rel_bad)
            _, g6_bad = rehearse_mod.gate_g6_host_launchers(rel_bad, bundles_dir=bundles_dir)
        self.assertTrue(any('piano-unlockd' in p for p in g5_bad), g5_bad)
        self.assertTrue(any('piano-sleepd' in p for p in g5_bad), g5_bad)
        self.assertTrue(any('PREBUILT-SHA256SUMS' in p for p in g6_bad), g6_bad)


if __name__ == '__main__':
    unittest.main()
