#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Release artifact preflight audit and virtual tablet flashing/upgrade simulation harness (W-397).

Part A audits the packed bytes of DIST_DIR (installer.img initramfs, the four .tar.zst prebuilt archives,
optional DirectMetal/DirectInfer standalone packs, host launchers and PREBUILT-SHA256SUMS) across 12 hard
historical pitfall checks grouped into gates G1..G7.

Part B unpacks /opt/piano/src/tooling/installer and /bin/piano-self-image from DIST_DIR/installer.img (and
PREV_DIST_DIR/installer.img for 2-pass OTA rehearsal) and executes those exact unpacked scripts in isolated
virtual-tablet subprocesses backed by a local HTTP server across 10 end-to-end flashing, upgrade, minor-OTA
firmware, slot-recovery, every-HyperOS, other-build and zero-proxy Mainland China network fault scenarios.
"""
import argparse
from contextlib import contextmanager
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import importlib.util
import io
import json
import lzma
import os
from pathlib import Path, PurePosixPath
import re
import runpy
import shlex
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import threading
import time
import tomllib
import types
import urllib.error
import urllib.parse
import urllib.request
import zlib

REPO = Path(__file__).resolve().parents[2]
if not (len(sys.argv) >= 2 and sys.argv[1] == '--_sim-worker'):
    sys.path[:0] = [
        str(REPO / 'tooling/build/support'),
        str(REPO / 'tooling/installer'),
        str(REPO / 'tooling/adt'),
        str(REPO / 'tooling/k27'),
    ]
else:
    sys.path.append(str(REPO / 'tooling/build/support'))
    sys.path.append(str(REPO / 'tooling/adt'))
    sys.path.append(str(REPO / 'tooling/k27'))
import device_tree  # noqa: E402
import guard  # noqa: E402
import prebuilt  # noqa: E402
import userland_seed  # noqa: E402

PAGE = 4096
EM_AARCH64 = 183
LAUNCHD_CACHE_MARK = b"k27: launchd's dyld policy"   # a kernel with patches/k27-full-volume 0002 says this at launchd's start
RETIRED_APPS = (
    '/Applications/PianoTabletSettings.app',
    '/Applications/PianoRemote.app',
    '/Applications/PianoCameraCapture.app',
    '/Library/PreferencePanes/PianoTablet.prefPane',
)
MANDATORY_BINS = (
    'bin/piano-self-image',
    'bin/installer-server',
    'bin/installer-device',
    'bin/piano-net',
    'bin/installer-mark',
    'opt/piano/ui/piano-installer-ui',
)
MANDATORY_MODULES = (
    # Storage & filesystem modules
    'dm-mod.ko',
    'erofs.ko',
    'apfs.ko',
    'hfsplus.ko',
    'exfat.ko',
    # Charging & battery modules (W-367)
    'xiaomi_mca.ko',
    'sc8541_charger.ko',
    'qcom_battmgr.ko',
    # Display / USB-C / ADSP / Wi-Fi modules
    'fsa4480.ko',
    'pmic_glink.ko',
    'pmic_glink_altmode.ko',
    'ucsi_glink.ko',
    'typec_ucsi.ko',
    'qcom_q6v5_pas.ko',
    'ath12k_wifi7.ko',
)
RUNTIME_EXTRACT_PREFIXES = ('init', 'etc/', 'bin/', 'opt/piano/')


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def sha256_file(path):
    with Path(path).open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def load_repo_module(name, relative):
    spec = importlib.util.spec_from_file_location(name, REPO / relative)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def unpack_boot_v2(image_bytes):
    """Unpack Android boot image v2 -> dict(kernel_gz, kernel, ramdisk, dtb, cmdline)."""
    if len(image_bytes) < PAGE or image_bytes[:8] != b'ANDROID!':
        raise ValueError('installer.img: missing ANDROID! magic')
    ksize, _, rsize = struct.unpack_from('<3I', image_bytes, 8)
    page_size, header_ver = struct.unpack_from('<2I', image_bytes, 36)
    if (page_size, header_ver) != (PAGE, 2):
        raise ValueError(f'installer.img: expected page_size=4096 header_version=2, got {(page_size, header_ver)}')
    dsize = struct.unpack_from('<I', image_bytes, 1648)[0]
    up = lambda n: -(-n // PAGE) * PAGE  # noqa: E731
    koff = PAGE
    roff = koff + up(ksize)
    doff = roff + up(rsize)
    if doff + dsize > len(image_bytes) or not ksize or not rsize or not dsize:
        raise ValueError('installer.img: truncated or empty kernel/ramdisk/dtb segment')
    kernel_gz = image_bytes[koff:koff + ksize]
    ramdisk = image_bytes[roff:roff + rsize]
    dtb = image_bytes[doff:doff + dsize]
    cmdline = image_bytes[64:576].split(b'\0', 1)[0].decode('ascii', 'replace')
    try:
        kernel = zlib.decompress(kernel_gz, wbits=31)
    except zlib.error as error:
        raise ValueError(f'installer.img: kernel segment is not valid gzip: {error}') from error
    return dict(
        kernel_gz=kernel_gz,
        kernel=kernel,
        ramdisk=ramdisk,
        dtb=dtb,
        cmdline=cmdline,
    )


def parse_cpio_newc(raw):
    """Parse uncompressed newc cpio archive into (files, modes, symlinks)."""
    files, modes, symlinks = {}, {}, {}
    at = 0
    while at + 110 <= len(raw) and raw[at:at + 6] == b'070701':
        fields = [int(raw[at + 6 + 8 * i:at + 14 + 8 * i], 16) for i in range(13)]
        name_len, body_len = fields[11], fields[6]
        name = raw[at + 110:at + 110 + name_len - 1].decode('utf-8', 'replace')
        start = (at + 110 + name_len + 3) & ~3
        if name == 'TRAILER!!!':
            return files, modes, symlinks
        body = raw[start:start + body_len]
        mode = fields[1]
        norm = name.lstrip('./')
        if norm:
            modes[norm] = mode
            kind = mode & 0o170000
            if kind == 0o100000:
                files[norm] = body
            elif kind == 0o120000:
                symlinks[norm] = body.decode('utf-8', 'replace')
        at = (start + body_len + 3) & ~3
    raise ValueError('initramfs: truncated or malformed newc cpio stream (missing TRAILER!!!)')


class UnpackedRelease:
    """Cached unpacked view of a release DIST_DIR for deterministic multi-gate inspection and simulation."""

    def __init__(self, dist_dir, temp_root, load_archives=True):
        self.dist = Path(dist_dir).resolve()
        self.temp_root = Path(temp_root)
        self.manifest_path = self.dist / prebuilt.MANIFEST_NAME
        self.sums_path = self.dist / prebuilt.SUMS_NAME
        self.installer_path = self.dist / prebuilt.INSTALLER_NAME
        self.manifest = json.loads(self.manifest_path.read_text()) if self.manifest_path.is_file() else {}
        self.sums_text = self.sums_path.read_text() if self.sums_path.is_file() else ''
        self.boot = unpack_boot_v2(self.installer_path.read_bytes())
        if shutil.which('xz'):
            cpio_bytes = subprocess.run(['xz', '-dc'], input=self.boot['ramdisk'], check=True, capture_output=True).stdout
        else:
            cpio_bytes = lzma.decompress(self.boot['ramdisk'])
        self.files, self.modes, self.symlinks = parse_cpio_newc(cpio_bytes)
        self.archives = {}
        if load_archives:
            for role, name in prebuilt.ARCHIVE_NAMES.items():
                path = self.dist / name
                if path.is_file():
                    self.archives[role] = prebuilt.read_archive(path)
        self.runtime_root = self.temp_root / f'runtime-{self.dist.name}-{id(self)}'
        self._materialized = False

    def materialize_runtime(self):
        """Extract Python/shell runtime files from initramfs onto disk so Part B runs the packed installer code."""
        if self._materialized:
            return self.runtime_root
        self.runtime_root.mkdir(parents=True, exist_ok=True)
        for rel, body in self.files.items():
            if rel == 'init' or any(rel.startswith(p) for p in RUNTIME_EXTRACT_PREFIXES[1:]):
                if rel.startswith('etc/ssl/'):
                    continue
                target = (self.runtime_root / rel).resolve()
                if not target.is_relative_to(self.runtime_root.resolve()):
                    raise ValueError(f'initramfs path escapes root: {rel}')
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(body)
                mode = self.modes.get(rel, 0o644) & 0o777
                target.chmod(mode or 0o644)
        self._materialized = True
        return self.runtime_root


# ---------------------------------------------------------------------------
# Part A: 7 Gates / 12 Scripted Historical Pitfall Sub-Checks on DIST_DIR
# ---------------------------------------------------------------------------

def _cmdline_kv(cmdline):
    out = {}
    for token in cmdline.split():
        if '=' in token:
            k, v = token.split('=', 1)
            out[k] = v
    return out


def gate_g1_initramfs_metadata(rel):
    """G1 (W-395): initramfs metadata, version, URL, SHA-256 and archive_sizes consistency."""
    problems = []
    checks = []
    manifest_ver = rel.manifest.get('version')
    if not isinstance(manifest_ver, str) or not manifest_ver.strip():
        problems.append('prebuilt-manifest.json missing valid "version"')
        manifest_ver = ''

    # Sub-check 1: boot v2 cmdline + /etc/piano-installer.json
    kv = _cmdline_kv(rel.boot['cmdline'])
    want_initrd = sha256_bytes(rel.boot['ramdisk'])
    want_kernel = sha256_bytes(rel.boot['kernel'])
    want_dtb = sha256_bytes(rel.boot['dtb'])
    if kv.get('rdinit') != '/init':
        problems.append(f'cmdline rdinit={kv.get("rdinit")!r}, expected "/init"')
    if kv.get('piano.installer') != '1':
        problems.append('cmdline missing piano.installer=1')
    if kv.get('piano.initrd_sha256') != want_initrd:
        problems.append(f'cmdline piano.initrd_sha256={kv.get("piano.initrd_sha256")!r} != sha256(initramfs) {want_initrd}')

    raw_meta = rel.files.get('etc/piano-installer.json')
    if raw_meta is None:
        problems.append('initramfs missing /etc/piano-installer.json')
    else:
        try:
            meta = json.loads(raw_meta.decode('utf-8'))
        except (UnicodeDecodeError, ValueError) as exc:
            problems.append(f'/etc/piano-installer.json invalid JSON: {exc}')
            meta = {}
        if meta.get('version') != manifest_ver:
            problems.append(f'/etc/piano-installer.json version={meta.get("version")!r} != manifest version {manifest_ver!r}')
        url = str(meta.get('url', ''))
        want_suffix = f'/v{manifest_ver}/installer.img'
        if not url.endswith(want_suffix):
            problems.append(f'/etc/piano-installer.json url={url!r} does not end with {want_suffix!r}')
        if meta.get('kernel_sha256') != want_kernel:
            problems.append(f'/etc/piano-installer.json kernel_sha256={meta.get("kernel_sha256")!r} != sha256(Image) {want_kernel}')
        if meta.get('dtb_sha256') != want_dtb:
            problems.append(f'/etc/piano-installer.json dtb_sha256={meta.get("dtb_sha256")!r} != sha256(piano.dtb) {want_dtb}')
    checks.append('G1.1 boot-v2 cmdline & /etc/piano-installer.json')

    # Sub-check 2: /opt/piano/release.json, /opt/piano/src/VERSION & /opt/piano/prebuilt.sha256
    src_ver_bytes = rel.files.get('opt/piano/src/VERSION')
    if src_ver_bytes is None:
        problems.append('initramfs missing /opt/piano/src/VERSION')
    elif src_ver_bytes.decode('utf-8', 'replace').strip() != manifest_ver:
        problems.append(
            f'/opt/piano/src/VERSION={src_ver_bytes.decode("utf-8", "replace").strip()!r} != manifest version {manifest_ver!r}'
        )

    raw_rel = rel.files.get('opt/piano/release.json')
    if raw_rel is None:
        problems.append('initramfs missing /opt/piano/release.json')
    else:
        try:
            rdoc = json.loads(raw_rel.decode('utf-8'))
        except (UnicodeDecodeError, ValueError) as exc:
            problems.append(f'/opt/piano/release.json invalid JSON: {exc}')
            rdoc = {}
        if rdoc.get('version') != manifest_ver:
            problems.append(f'/opt/piano/release.json version={rdoc.get("version")!r} != manifest version {manifest_ver!r}')
        assets = str(rdoc.get('assets', ''))
        if not assets.endswith(f'/v{manifest_ver}'):
            problems.append(f'/opt/piano/release.json assets={assets!r} does not end with /v{manifest_ver}')
        want_sizes = {}
        for role, fname in prebuilt.ARCHIVE_NAMES.items():
            fpath = rel.dist / fname
            if not fpath.is_file():
                problems.append(f'missing archive {fname}')
            else:
                actual_size = fpath.stat().st_size
                want_sizes[fname] = actual_size
                m_bytes = ((rel.manifest.get('archives') or {}).get(role) or {}).get('bytes')
                if m_bytes != actual_size:
                    problems.append(f'manifest archives.{role}.bytes={m_bytes} != disk size {actual_size}')
        if rdoc.get('archive_sizes') != want_sizes:
            problems.append(f'/opt/piano/release.json archive_sizes={rdoc.get("archive_sizes")} != {want_sizes}')

    in_sums = rel.files.get('opt/piano/prebuilt.sha256')
    if in_sums is None:
        problems.append('initramfs missing /opt/piano/prebuilt.sha256')
    elif not rel.sums_path.is_file():
        problems.append('DIST_DIR missing PREBUILT-SHA256SUMS')
    else:
        dist_lines = rel.sums_text.splitlines()
        installer_lines = [ln for ln in dist_lines if ln.endswith('  installer.img')]
        expected_embedded = [ln for ln in dist_lines if not ln.endswith('  installer.img')]
        actual_embedded = in_sums.decode('utf-8', 'replace').splitlines()
        if actual_embedded != expected_embedded:
            problems.append('/opt/piano/prebuilt.sha256 does not match DIST_DIR/PREBUILT-SHA256SUMS archive lines')
        want_inst_line = f'{sha256_file(rel.installer_path)}  installer.img'
        if installer_lines != [want_inst_line]:
            problems.append(f'PREBUILT-SHA256SUMS installer.img entry {installer_lines} != {[want_inst_line]}')
    checks.append('G1.2 /opt/piano/release.json, archive_sizes & prebuilt.sha256')
    return checks, problems


def gate_g2_runtime_tools_and_modules(rel):
    """G2 (W-366 / W-367): mandatory initramfs binaries, ARM64 UI ELF, charging/display .ko modules, and lo bring-up."""
    problems = []
    checks = []

    # Sub-check 3: mandatory tools + ARM64 ELF UI
    for path in MANDATORY_BINS:
        if path not in rel.files and path not in rel.symlinks:
            problems.append(f'initramfs missing mandatory tool {path}')
        elif path in rel.files and not (rel.modes.get(path, 0) & 0o111):
            problems.append(f'initramfs tool {path} is not executable')
    ui = rel.files.get('opt/piano/ui/piano-installer-ui', b'')
    if len(ui) < 20 or ui[:4] != b'\x7fELF':
        problems.append('opt/piano/ui/piano-installer-ui is not an ELF binary')
    else:
        ei_class, ei_data = ui[4], ui[5]
        e_machine = struct.unpack_from('<H', ui, 18)[0]
        if (ei_class, ei_data, e_machine) != (2, 1, EM_AARCH64):
            problems.append(
                f'opt/piano/ui/piano-installer-ui ELF header {(ei_class, ei_data, e_machine)} != 64-bit LE ARM64 (2, 1, 183)'
            )
    checks.append('G2.1 mandatory initramfs tools & ARM64 UI ELF')

    # Sub-check 4: charging/display/USB-C/storage kernel modules + /init loopback bring-up
    ko_names = {PurePosixPath(p).name for p in rel.files if p.startswith('lib/modules/') and p.endswith('.ko')}
    load_lists = (
        rel.files.get('etc/piano-modules-storage', b'').decode('utf-8', 'replace')
        + '\n'
        + rel.files.get('etc/piano-modules', b'').decode('utf-8', 'replace')
    )
    loaded_kos = {PurePosixPath(line.strip()).name for line in load_lists.splitlines() if line.strip()}
    for mod in MANDATORY_MODULES:
        if mod not in ko_names:
            problems.append(f'initramfs missing kernel module lib/modules/{mod}')
        elif mod != 'apfs.ko' and mod != 'sc8541_charger.ko' and mod not in loaded_kos:
            # apfs.ko is loaded on demand by apfs_vm; sc8541_charger.ko is a dependency of xiaomi_mca.ko (also in piano-modules)
            problems.append(f'kernel module {mod} absent from /etc/piano-modules* load order')
        elif mod == 'sc8541_charger.ko' and mod not in loaded_kos:
            problems.append('sc8541_charger.ko absent from /etc/piano-modules load order')

    init_text = rel.files.get('init', b'').decode('utf-8', 'replace')
    if 'ip link set lo up' not in init_text and 'ifconfig lo 127.0.0.1 up' not in init_text:
        problems.append('/init does not bring up loopback interface lo (W-366)')
    if 'xiaomi_mca' not in init_text:
        problems.append('/init missing xiaomi_mca steady PD buck charging configuration (W-367)')
    checks.append('G2.2 charging/display/USB-C modules & /init lo bring-up')
    return checks, problems


def _synthetic_thp_ini(vendor_id):
    xmap = ', '.join(str(r * 50) for r in range(40) for _ in range(60))
    ymap = ', '.join(str(c * 50) for _ in range(40) for c in range(60))
    return (
        f'project_vendor_id = {vendor_id}\n'
        'hal_row_num = 40\nhal_col_num = 60\nnormal_super_resolution = 10\n'
        'display_x_resolution = 2136\ndisplay_y_resolution = 3200\n'
        'cfg_lcd_base_edge = 10\n'
        'cfg_lcd_x_l_edge = 5\ncfg_lcd_x_r_edge = 5\ncfg_lcd_y_u_edge = 5\ncfg_lcd_y_d_edge = 5\n'
        'cfg_k_x_l_edge = 1\ncfg_k_x_r_edge = 1\ncfg_k_y_u_edge = 1\ncfg_k_y_d_edge = 1\n'
        f'default_mapping_x = {{ {xmap} }}\n'
        f'default_mapping_y = {{ {ymap} }}\n'
    ).encode('utf-8')


def gate_g3_touch_y_inversion(rel):
    """G3 (ccd06d4bf2): BOE (vendor 26) & CSOT (vendor 4) Y-inversion in initramfs and PianoTouch kext objects."""
    problems = []
    checks = []

    # Sub-check 5: initramfs touch.py + extract-thp-config.py execution on BOE & CSOT panels
    runtime = rel.materialize_runtime()
    touch_py = runtime / 'opt/piano/src/tooling/installer/touch.py'
    extract_py = runtime / 'opt/piano/src/tooling/installer/extract-thp-config.py'
    if not touch_py.is_file() or not extract_py.is_file():
        problems.append('initramfs missing opt/piano/src/tooling/installer/{touch.py,extract-thp-config.py}')
    else:
        probe_code = """
import json, sys, tempfile
from pathlib import Path
from unittest import mock
root = Path(sys.argv[1])
sys.path[:0] = [str(root / 'opt/piano/src/tooling/installer')]
import touch, stock_firmware
from local import LocalSerial

with tempfile.TemporaryDirectory() as tmp:
    t = Path(tmp)
    shell = LocalSerial(t)
    (t / 'run/piano').mkdir(parents=True)
    node = t / 'sys/class/misc/nvt-thp-0'
    (node / 'device').mkdir(parents=True)
    odm = t / 'odm'
    (odm / 'etc/thp').mkdir(parents=True)
    for panel, ini in (('boe', sys.argv[2]), ('csot', sys.argv[3])):
        (odm / f'etc/thp/piano_nova_{panel}_thp_config.ini').write_text(ini)
    class FakeReader:
        def root(self, _part):
            return odm
    from contextlib import contextmanager
    @contextmanager
    def fake_stock(_shell):
        yield FakeReader()
    out = {}
    with mock.patch.object(stock_firmware, 'stock', fake_stock):
        for panel in ('boe', 'csot'):
            (node / 'device/panel_vendor').write_text(panel + '\\n')
            touch.calibrate(shell, node)
            out[panel] = json.loads((t / 'run/piano/thp-calibration.json').read_text())
    print("G3_JSON:" + json.dumps(out))
"""
        done = subprocess.run(
            [
                sys.executable,
                '-B',
                '-c',
                probe_code,
                str(runtime),
                _synthetic_thp_ini(26).decode(),
                _synthetic_thp_ini(4).decode(),
            ],
            capture_output=True,
            text=True,
        )
        json_line = next((ln[8:] for ln in reversed(done.stdout.splitlines()) if ln.startswith('G3_JSON:')), None)
        if done.returncode != 0 or not json_line:
            problems.append(f'initramfs touch.py calibration probe failed: {(done.stderr or done.stdout).strip()[-240:]}')
        else:
            parsed = json.loads(json_line)
            for panel, vid in (('boe', 26), ('csot', 4)):
                doc = parsed.get(panel) or {}
                if doc.get('project_vendor_id') != vid or doc.get('invert_y') is not True:
                    problems.append(
                        f'initramfs touch.py {panel} produced vendor={doc.get("project_vendor_id")}, invert_y={doc.get("invert_y")!r} (expected {vid}, True)'
                    )
    checks.append('G3.1 initramfs touch.py BOE & CSOT invert_y=true')

    # Sub-check 6: PianoTouch prebuilt kext objects & TouchMatrix.h orientation
    kexts = rel.archives.get('kexts', {})
    touch_members = {k: v for k, v in kexts.items() if k.startswith('native-kexts/PianoTouch/')}
    if not touch_members:
        problems.append('piano-prebuilt-kexts.tar.zst missing native-kexts/PianoTouch/')
    else:
        for name, body in sorted(touch_members.items()):
            if 'PianoTouchCalibration.h' in name or b'CalibrationPresent = true' in body:
                problems.append(f'{name}: contains single-unit touch calibration residue')
            if name.endswith('.o'):
                if b'PIANO_TOUCH_INVERT_Y' in body:
                    problems.append(f'{name}: contains single-device PIANO_TOUCH_INVERT_Y build override residue')
                if b'BOE panel: as processor Y' in body:
                    problems.append(f'{name}: contains pre-ccd06d4bf2 unflipped BOE orientation ("BOE panel: as processor Y")')
        pt_obj = touch_members.get('native-kexts/PianoTouch/PianoTouch.o', b'')
        if b'BOE panel: Y reversed' not in pt_obj or b'CSOT panel: Y reversed' not in pt_obj:
            problems.append(
                'native-kexts/PianoTouch/PianoTouch.o missing dual-panel flipY markers ("BOE panel: Y reversed" & "CSOT panel: Y reversed")'
            )
    matrix_h = REPO / 'package/PianoTouch/TouchMatrix.h'
    if matrix_h.is_file():
        mtext = matrix_h.read_text()
        if 'o.panel != kPanelBoe' in mtext or 'BOE panel: as processor Y' in mtext:
            problems.append('repo package/PianoTouch/TouchMatrix.h still excludes BOE from flipY')
    checks.append('G3.2 PianoTouch kext BOE/CSOT flipY & zero PIANO_TOUCH_INVERT_Y residue')
    return checks, problems


def _verify_pack_manifest(dist, manifest_name, problems):
    mpath = dist / manifest_name
    if not mpath.is_file():
        return None
    doc = json.loads(mpath.read_text())
    name = doc.get('name', manifest_name.split('.')[0])
    ver = doc.get('version', '1.0.0')
    arch = doc.get('arch', 'arm64e')
    archive = dist / f'{name}-{ver}-{arch}.tar.gz'
    if not archive.is_file():
        problems.append(f'{manifest_name} present in DIST_DIR without matching {archive.name}')
        return None
    actual_sha = sha256_file(archive)
    if doc.get('pack_sha256') != actual_sha:
        problems.append(f'{manifest_name}: pack_sha256 {doc.get("pack_sha256")} != sha256({archive.name}) {actual_sha}')
        return None
    members = {}
    with tarfile.open(archive, 'r:gz') as tar:
        for m in tar.getmembers():
            rel = PurePosixPath(m.name.removeprefix('./'))
            if rel.is_absolute() or '..' in rel.parts:
                problems.append(f'{archive.name}: unsafe member path {m.name!r}')
                continue
            if m.isfile():
                members[rel.as_posix()] = tar.extractfile(m).read()
    expected = {row['path']: (row['size'], row['sha256']) for row in doc.get('files', ())}
    for path, (size, digest) in sorted(expected.items()):
        if path not in members:
            problems.append(f'{archive.name}: missing manifest file {path}')
        elif len(members[path]) != size or sha256_bytes(members[path]) != digest:
            problems.append(f'{archive.name}: digest/size mismatch on {path}')
    return archive, doc, members


def gate_g4_cross_kext_and_gpu_abi(rel, kc_path=None):
    """G4: 33-kext objects.json + 0 unresolved cross-kext symbols + 26C91 Boot KC / DirectMetal ABI v6 gate."""
    problems = []
    checks = []

    # Sub-check 7: kext inventory + cross-kext symbol verification against packed kernel.macho
    cki = load_repo_module('check_kext_imports_gate', 'tooling/k27/check-kext-imports.py')
    expected_kexts = set(cki.config_kexts(REPO))
    scripts = cki.build_scripts(REPO)
    kexts = rel.archives.get('kexts', {})
    kernel_members = rel.archives.get('kernel', {})
    if prebuilt.KERNEL not in kernel_members:
        problems.append(f'{prebuilt.ARCHIVE_NAMES["kernel"]}: missing {prebuilt.KERNEL}')
    else:
        with tempfile.TemporaryDirectory(dir=rel.temp_root, prefix='g4-kexts-') as tmp:
            t = Path(tmp)
            kpath = t / 'kernel.macho'
            kpath.write_bytes(kernel_members[prebuilt.KERNEL])
            for name, data in kexts.items():
                out = t / name
                out.parent.mkdir(parents=True, exist_ok=True)
                out.write_bytes(data)
            present_kexts = set()
            records = []
            for listing in sorted((t / 'native-kexts').glob('*/objects.json')):
                kext = listing.parent.name
                present_kexts.add(kext)
                try:
                    objs = json.loads(listing.read_text())
                except ValueError as exc:
                    problems.append(f'{kext}/objects.json invalid JSON: {exc}')
                    continue
                if not objs or not isinstance(objs, list):
                    problems.append(f'{kext}/objects.json must list at least one object')
                    continue
                resolved = []
                for obj in objs:
                    opath = listing.parent / Path(obj).name
                    if not opath.is_file():
                        problems.append(f'{kext}/objects.json references missing {obj}')
                    else:
                        resolved.append(str(opath))
                script = scripts.get(kext)
                records.append({
                    'name': kext,
                    'objects': resolved,
                    'libraries': cki.declared_libraries(REPO, kext, expected_kexts),
                    'prefixes': cki.library_prefixes(script) if script else set(cki.DEFAULT_LIBRARY_PREFIXES),
                    'gated': bool(script and 'check-kext-imports.py' in script.read_text()),
                })
            missing_drivers = sorted(expected_kexts - present_kexts)
            if missing_drivers:
                problems.append(f'piano-prebuilt-kexts.tar.zst missing drivers: {missing_drivers}')
            if records and not problems:
                try:
                    ksyms = cki.kernel_symbols(kpath)
                    _, _, failures, _, refused = cki.analyze(records, ksyms)
                    problems.extend(refused)
                    if failures:
                        sample = '; '.join(f'{k}:{sym} (in {owners})' for k, sym, _, owners in failures[:5])
                        problems.append(f'{len(failures)} unresolved cross-kext symbol(s): {sample}')
                except (SystemExit, struct.error, ValueError) as exc:
                    problems.append(f'cross-kext symbol check failed: {exc}')
    checks.append('G4.1 33-kext objects.json & cross-kext symbol resolution')

    # Sub-check 8: DirectMetal / NativeAdrenoMetal6.bundle <-> Boot KC ABI v6 + scanout check
    gpu_abi = load_repo_module('check_gpu_abi_match_gate', 'tooling/k27/check-gpu-abi-match.py')
    header = REPO / 'package/PianoA830/adreno830/NativeAdrenoABI.h'
    expected_abi, _ = gpu_abi.header_versions(header)
    userland = rel.archives.get('userland', {})
    with tempfile.TemporaryDirectory(dir=rel.temp_root, prefix='g4-gpu-') as tmp:
        t = Path(tmp)
        for name, data in userland.items():
            if 'NativeAdrenoMetal' in name:
                p = t / name
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_bytes(data)
        bundles = sorted((t / 'userland').glob('NativeAdrenoMetal*.bundle'))
        if len(bundles) != 1:
            problems.append(f'expected 1 NativeAdrenoMetal*.bundle in userland archive, found {[b.name for b in bundles]}')
        else:
            bundle = bundles[0]
            try:
                gpu_abi.check_built_plugin(bundle)
            except (gpu_abi.Refused, gpu_abi.Unreadable) as exc:
                problems.append(f'userland {bundle.name} scanout marker check failed: {exc}')
            direct_dylib = bundle / 'Contents/MacOS/libpiano_a830_direct.dylib'
            plugin_exe = bundle / 'Contents/MacOS/NativeAdrenoMetal'
            if direct_dylib.is_file():
                d_marks = gpu_abi.markers(direct_dylib.read_bytes())
                e_marks = gpu_abi.markers(plugin_exe.read_bytes()) if plugin_exe.is_file() else []
                if d_marks != [expected_abi] or (e_marks and e_marks != [expected_abi]):
                    problems.append(
                        f'{bundle.name} ABI markers dylib={d_marks} plugin={e_marks} != expected [v{expected_abi}]'
                    )
            if kc_path is not None:
                try:
                    ver, _ = gpu_abi.run(Path(kc_path), bundle, header=header, quiet=True)
                    if ver != expected_abi:
                        problems.append(f'KC <-> {bundle.name} agreed on ABI v{ver}, expected v{expected_abi}')
                except (gpu_abi.Refused, gpu_abi.Unreadable) as exc:
                    problems.append(f'check-gpu-abi-match against {kc_path} failed: {exc}')

        dm = _verify_pack_manifest(rel.dist, 'directmetal.manifest.json', problems)
        if dm is not None:
            _, dm_doc, dm_members = dm
            if (dm_doc.get('abi_requirements') or {}).get('a830_user_client') != expected_abi:
                problems.append(f'directmetal.manifest.json a830_user_client != {expected_abi}')
            dm_root = t / 'dm-pack'
            for mpath, mdata in dm_members.items():
                if mpath.startswith('NativeAdrenoMetal'):
                    out = dm_root / mpath
                    out.parent.mkdir(parents=True, exist_ok=True)
                    out.write_bytes(mdata)
            dm_bundles = sorted(dm_root.glob('NativeAdrenoMetal*.bundle'))
            if dm_bundles:
                try:
                    gpu_abi.check_built_plugin(dm_bundles[0])
                    if kc_path is not None:
                        gpu_abi.run(Path(kc_path), dm_bundles[0], header=header, quiet=True)
                except (gpu_abi.Refused, gpu_abi.Unreadable) as exc:
                    problems.append(f'standalone DirectMetal pack ABI check failed: {exc}')
        _verify_pack_manifest(rel.dist, 'directinfer.manifest.json', problems)

    checks.append(f'G4.2 NativeAdrenoMetal ABI v{expected_abi} & standalone pack integrity')
    return checks, problems


def _version_tuple(ver_str):
    nums = [int(x) for x in re.findall(r'\d+', str(ver_str or ''))[:3]]
    return tuple(nums + [0] * (3 - len(nums)))


def gate_g5_userland_camera_wallpaper_sip(rel):
    """G5 (W-378 / W-379 / W-384): userland SHA256SUMS, retired apps absent, camera sysext pre-trust, wallpaper, lp-sip0."""
    problems = []
    checks = []
    setup = rel.archives.get('setup', {})
    userland = rel.archives.get('userland', {})
    manifest_ver = str(rel.manifest.get('version') or '').strip()

    # Sub-check 9: userland-update.tar SHA256SUMS, retired apps absent, camera sysext & static wallpaper helpers
    pkg_bytes = setup.get(f'setup/{userland_seed.PACKAGE}')
    apply_bytes = setup.get(f'setup/{userland_seed.APPLY}')
    if not pkg_bytes or not apply_bytes:
        problems.append('piano-prebuilt-setup.tar.zst missing userland-update.tar or apply-update.sh')
    else:
        if userland.get(f'userland/{userland_seed.PACKAGE}') != pkg_bytes:
            problems.append('userland/userland-update.tar differs from setup/userland-update.tar')
        if userland.get(f'userland/{userland_seed.APPLY}') != apply_bytes:
            problems.append('userland/apply-update.sh differs from setup/apply-update.sh')
        pkg_sha = sha256_bytes(pkg_bytes)
        if pkg_sha.encode() not in apply_bytes:
            problems.append('apply-update.sh does not pin sha256(userland-update.tar)')
        if re.search(rb'\bnohup\s+sh\b', apply_bytes):
            problems.append('apply-update.sh invokes /usr/bin/nohup which fails with ESRCH in macOS 27.3.1 launchd jobs (W-402)')
        with tempfile.NamedTemporaryFile(dir=rel.temp_root, suffix='.tar') as tf:
            tf.write(pkg_bytes)
            tf.flush()
            try:
                files = userland_seed.read(Path(tf.name))
            except (OSError, ValueError, tarfile.TarError) as exc:
                problems.append(f'userland-update.tar failed SHA256SUMS integrity check: {exc}')
                files = {}
        if files:
            if 'manifest.tsv' not in files:
                problems.append('userland-update.tar missing manifest.tsv')
            else:
                rows = userland_seed.rows(files)
                active_dests = {}
                for row in rows:
                    if len(row) < 9:
                        problems.append(f'manifest.tsv malformed row: {row!r}')
                        continue
                    unit, kind, on, _, _, _, sha, staged, dest = row[:9]
                    if on == '1' and kind == 'file':
                        active_dests[dest] = (unit, sha, staged)
                        if staged not in files:
                            problems.append(f'manifest.tsv {unit} references missing staged file {staged}')
                        elif sha256_bytes(files[staged][0]) != sha:
                            problems.append(f'manifest.tsv {unit} ({dest}) sha256 {sha} != staged file digest')

                for prefix in RETIRED_APPS:
                    if any(d == prefix or d.startswith(prefix + '/') for d in active_dests):
                        problems.append(f'retired desktop bundle {prefix} is still staged (W-378/W-445)')

                required_dests = (
                    '/usr/local/libexec/piano-camera-activate',
                    '/Applications/PianoCamera.app/Contents/MacOS/PianoCamera',
                    '/Applications/PianoCamera.app/Contents/Resources/AppIcon.icns',
                    '/Applications/PianoCamera.app/Contents/Library/SystemExtensions/'
                    'com.unixnu.PianoCamera.Extension.systemextension/Contents/MacOS/com.unixnu.PianoCamera.Extension',
                    '/usr/local/libexec/piano-still-wallpaper',
                    '/usr/local/libexec/piano-wallpaper-sync',
                    '/usr/local/libexec/piano-update/piano-esp-fat',
                    '/Library/Preferences/SystemConfiguration/com.apple.DiskArbitration.diskarbitrationd.plist',
                )
                for req in required_dests:
                    if req not in active_dests:
                        problems.append(f'userland-update.tar missing required destination {req}')
                for dest in sorted(d for d in active_dests if d.startswith('/Library/Preferences/FeatureFlags/')):
                    problems.append(f'{dest} is staged: FSKit keeps its defaults, exFAT and FAT need it (W-548)')
                if _version_tuple(manifest_ver) >= (1, 3, 0):
                    v130_dests = (
                        '/Applications/PianoMonitor.app/Contents/Resources/VERSION',
                        '/usr/local/libexec/piano-unlockd',
                        '/usr/local/bin/piano-unlock-ctl',
                        '/Library/Security/SecurityAgentPlugins/PianoUnlock.bundle/Contents/MacOS/PianoUnlock',
                        '/usr/local/libexec/piano-sleepd',
                        '/private/var/ngpu/app-library/LaunchDaemons/com.unixnu.piano-sleepd.plist',
                    )
                    for req in v130_dests:
                        if req not in active_dests:
                            problems.append(f'userland-update.tar missing required v1.3.0+ destination {req}')
                mon_ver_dest = '/Applications/PianoMonitor.app/Contents/Resources/VERSION'
                if mon_ver_dest in active_dests and manifest_ver:
                    mon_ver_staged = active_dests[mon_ver_dest][2]
                    mon_ver_raw = files.get(mon_ver_staged, (b'', 0))[0].decode('utf-8', 'replace')
                    mon_ver_line1 = (mon_ver_raw.splitlines() or [''])[0].strip()
                    if mon_ver_line1 != manifest_ver:
                        problems.append(
                            f'PianoMonitor VERSION line 1 is {mon_ver_line1!r}, expected {manifest_ver!r}'
                        )
                if '/usr/local/libexec/piano-update/piano-esp-fat' in active_dests:
                    esp_fat_staged = active_dests['/usr/local/libexec/piano-update/piano-esp-fat'][2]
                    esp_fat_bytes = files.get(esp_fat_staged, (b'', 0))[0]
                    if esp_fat_bytes[:4] != b'\xcf\xfa\xed\xfe':
                        problems.append('userland-update.tar piano-esp-fat is not a 64-bit arm64/arm64e Mach-O binary (W-402)')

                install_sh_bytes = files.get('install.sh', (b'', 0))[0]
                if not re.search(rb'exec\s+9>&-.*housekeeping\s+--delayed', install_sh_bytes):
                    problems.append(
                        'userland-update.tar install.sh missing "exec 9>&-" before background "housekeeping --delayed" (W-402 FD-9 deadlock)'
                    )

                sysext_dirs, sysext_files = userland_seed.camera_sysext_entries(files)
                by_name = {name: body for name, body, _ in sysext_files}
                if not sysext_dirs or 'Library/SystemExtensions/db.plist' not in by_name:
                    problems.append('camera_sysext_entries() did not produce pre-staged Library/SystemExtensions/db.plist (W-384)')
                else:
                    import plistlib
                    db = plistlib.loads(by_name['Library/SystemExtensions/db.plist'])
                    exts = db.get('extensions') or []
                    if len(exts) != 1 or exts[0].get('state') != 'activated_enabled':
                        problems.append('pre-seeded Library/SystemExtensions/db.plist is not activated_enabled')

    kexts = rel.archives.get('kexts', {})
    ufs_obj = kexts.get('native-kexts/NativeUfs/NativeUfs.o', b'')
    if b'UFS 4.0 EFI' not in ufs_obj or b'UFS 4.0 Shared' not in ufs_obj:
        problems.append(
            'native-kexts/NativeUfs/NativeUfs.o missing internal PianoDiskIdentity ("UFS 4.0 EFI" / "UFS 4.0 Shared") for ESP/Shared (W-402)'
        )
    ufs_cpp = REPO / 'package/NativeUfs/NativeUfs.cpp'
    if ufs_cpp.is_file():
        utext = ufs_cpp.read_text()
        m_esp = re.search(r'class\s+NativeUfsEspBlock\b.*?\bregisterService\s*\(\s*\)\s*;', utext, re.S)
        if not m_esp or 'pianodisk::publish' not in m_esp.group(0):
            problems.append('repo package/NativeUfs/NativeUfs.cpp NativeUfsEspBlock::start() missing pianodisk::publish before registerService() (W-402)')
    repo_install_sh = REPO / 'tooling/userland/install.sh'
    if repo_install_sh.is_file():
        if not re.search(r'exec\s+9>&-.*housekeeping\s+--delayed', repo_install_sh.read_text()):
            problems.append('repo tooling/userland/install.sh missing "exec 9>&-" on "housekeeping --delayed" (W-402)')

    checks.append('G5.1 userland SHA256SUMS, clean /Applications, camera pre-trust, static wallpaper, piano-esp-fat, ESP internal disk & FD-9 lock')

    # Sub-check 10: kernel.adt /chosen/asmb/lp-sip0 allows the camera SystemExtension (bit 0), and the system is not Apple-internal
    # (W-530): then the kernel itself has to let launchd use its shared cache directory, or macOS does not start.
    adt_bytes = setup.get('setup/kernel.adt')
    if not adt_bytes:
        problems.append('piano-prebuilt-setup.tar.zst missing setup/kernel.adt')
    else:
        try:
            _, chosen = device_tree._load(adt_bytes)
            asmb = device_tree.child(chosen, 'asmb')
            raw_sip = device_tree.get(asmb, 'lp-sip0') if asmb else None
            if not raw_sip or len(raw_sip) not in (4, 8):
                problems.append('setup/kernel.adt missing /chosen/asmb/lp-sip0 property')
            else:
                sip_val = int.from_bytes(raw_sip, 'little')
                if sip_val != 0x3:
                    problems.append(f'setup/kernel.adt /chosen/asmb/lp-sip0={sip_val:#x}, expected 0x3: bit 0 for the camera sysext, and '
                                    'never bit 4, which makes macOS Apple-internal (W-530)')
            if device_tree.get(chosen, 'internal-use-only-unit') is not None:
                problems.append('setup/kernel.adt /chosen has internal-use-only-unit: macOS takes the tablet for an Apple-internal one (W-530)')
        except ValueError as exc:
            problems.append(f'setup/kernel.adt invalid ADT: {exc}')
    if LAUNCHD_CACHE_MARK not in rel.archives.get('kernel', {}).get(prebuilt.KERNEL, b''):
        problems.append(f'{prebuilt.KERNEL} is built without patches/k27-full-volume 0002: launchd does not find the shared cache (W-530)')
    checks.append('G5.2 kernel.adt lp-sip0: camera sysext allowed, not Apple-internal, and the kernel that needs')
    return checks, problems


def _audit_install_cmd(raw_bytes):
    problems = []
    if b'\r\n' not in raw_bytes:
        problems.append('install.cmd missing CRLF line endings')
    if b'\n' in raw_bytes.replace(b'\r\n', b''):
        problems.append('install.cmd contains bare LF line endings')
    try:
        text = raw_bytes.decode('utf-8')
    except UnicodeDecodeError as exc:
        return [f'install.cmd is not valid UTF-8: {exc}']

    if re.search(r'\bset_active\s+a\b', text, re.I):
        problems.append('install.cmd contains legacy/blind "set_active a" command (W-385)')

    labels, targets = set(), set()
    paren_depth = 0
    saw_fix_guard = False
    saw_set_active_label = False
    for lineno, line in enumerate(text.splitlines(), 1):
        stripped = line.strip()
        if not stripped or re.match(r'^rem\b', stripped, re.I) or stripped.startswith('::'):
            continue
        if re.search(r'if\s+"%FIX_SLOT_A%"\s*==\s*"1"\s+goto\s+:do_set_slot_a', stripped, re.I):
            saw_fix_guard = True
        if m := re.fullmatch(r':([A-Za-z_][A-Za-z0-9_]*)', stripped):
            lbl = m[1].lower()
            labels.add(lbl)
            if lbl == 'do_set_slot_a':
                saw_set_active_label = True
            continue
        if '--set-active=a' in stripped and not saw_set_active_label and 'echo' not in stripped.lower():
            problems.append(f'install.cmd line {lineno}: --set-active=a appears before :do_set_slot_a guard')
        for m in re.finditer(r'\b(?:goto|call)\s+:([A-Za-z_][A-Za-z0-9_]*)', stripped, re.I):
            if m[1].lower() != 'eof':
                targets.add(m[1].lower())
        stripped = stripped.replace(':"=%', ':=%')   # %NAME:"=% takes the quotes out of NAME, and is no quote itself
        if stripped.count('"') % 2 != 0:
            problems.append(f'install.cmd line {lineno}: unbalanced double quotes')
        in_quote = False
        i = 0
        while i < len(stripped):
            ch = stripped[i]
            if ch == '^' and not in_quote and i + 1 < len(stripped):
                i += 2
                continue
            if ch == '"':
                in_quote = not in_quote
            elif not in_quote:
                if ch == '(' and not re.search(r'\becho$', stripped[:i], re.I):
                    paren_depth += 1
                elif ch == ')':
                    paren_depth -= 1
                    if paren_depth < 0:
                        problems.append(f'install.cmd line {lineno}: unmatched closing parenthesis')
                        paren_depth = 0
            i += 1
    if paren_depth != 0:
        problems.append('install.cmd has unbalanced parentheses')
    if undefined := sorted(targets - labels):
        problems.append(f'install.cmd has undefined label targets: {undefined}')
    if not (saw_fix_guard and saw_set_active_label):
        problems.append('install.cmd does not gate --set-active=a behind --fix-slot-a (:do_set_slot_a)')
    return problems


def gate_g6_host_launchers(rel, bundles_dir=None):
    """G6 (W-385): install.sh bash/sh syntax & executable mode, install.cmd CRLF/batch syntax, zero blind slot-A switch."""
    problems = []
    sh_path = rel.dist / 'install.sh'
    cmd_path = rel.dist / 'install.cmd'
    if not sh_path.is_file():
        problems.append('DIST_DIR missing install.sh')
    else:
        if not (sh_path.stat().st_mode & 0o111):
            problems.append('DIST_DIR/install.sh is not executable')
        for shell in ('bash', 'sh'):
            if shutil.which(shell):
                res = subprocess.run([shell, '-n', str(sh_path)], capture_output=True, text=True)
                if res.returncode != 0:
                    problems.append(f'{shell} -n install.sh failed: {(res.stderr or res.stdout).strip()}')
        sh_text = sh_path.read_text(errors='replace')
        if re.search(r'\bset_active\s+a\b', sh_text):
            problems.append('install.sh contains blind "set_active a" command (W-385)')
        if '[y/N]' in sh_text:
            problems.append('install.sh contains interactive [y/N] slot-switching prompt (W-385)')
        exec_set_active = [
            ln.strip()
            for ln in sh_text.splitlines()
            if '--set-active=a' in ln
            and not ln.lstrip().startswith('#')
            and not any(tok in ln for tok in ('printf', 'echo', 'die', '"', "'"))
        ]
        if exec_set_active or 'FIX_SLOT_A' not in sh_text or '[ "$FIX_SLOT_A" -ne 1 ]' not in sh_text:
            if 'fb --set-active=a' not in sh_text or '[ "$FIX_SLOT_A" -ne 1 ]' not in sh_text:
                problems.append('install.sh does not guard fastboot --set-active=a strictly behind --fix-slot-a')

    if not cmd_path.is_file():
        problems.append('DIST_DIR missing install.cmd')
    else:
        problems.extend(_audit_install_cmd(cmd_path.read_bytes()))

    if bundles_dir is not None:
        bdir = Path(bundles_dir).resolve()
        phb = load_repo_module('pack_host_bundles_gate', 'tooling/release/pack-host-bundles.py')
        ver = str(rel.manifest.get('version') or '').strip().removeprefix('v').removeprefix('V')
        _, remote_uefi = phb.remote_uefi_recipe(rel.dist)
        allowed_uefi = {sha: info[1] for sha, info in remote_uefi.items()}
        bsums_path = bdir / phb.BUNDLE_SUMS_NAME
        listed_bsums = {}
        if not bsums_path.is_file():
            problems.append(f'BUNDLES_DIR missing {phb.BUNDLE_SUMS_NAME}')
        else:
            for ln in bsums_path.read_text(errors='replace').splitlines():
                if m := re.fullmatch(r'([0-9a-f]{64})  (\S+)', ln.strip()):
                    listed_bsums[m.group(2)] = m.group(1)
                elif ln.strip():
                    problems.append(f'malformed {phb.BUNDLE_SUMS_NAME} line: {ln!r}')
        dist_sums_bytes = rel.sums_path.read_bytes() if rel.sums_path.is_file() else b''
        active_packs = [r['name'] for r in tomllib.loads((REPO / 'feeds.toml').read_text()).get('pack', ()) if r.get('name')]
        orig_pack_abi = dict(phb.update_package.PACK_ABI)
        phb.update_package.PACK_ABI = {k: orig_pack_abi[k] for k in active_packs if k in orig_pack_abi}
        try:
            for os_name in phb.OS_TARGETS:
                zname = phb.bundle_filename(ver, os_name)
                zpath = bdir / zname
                if not zpath.is_file():
                    problems.append(f'BUNDLES_DIR missing {zname}')
                    continue
                if listed_bsums and listed_bsums.get(zname) != sha256_file(zpath):
                    problems.append(f'{zname}: SHA-256 mismatch against {phb.BUNDLE_SUMS_NAME}')
                try:
                    phb.verify_host_bundle(zpath, os_name, ver, allowed_uefi_digests=allowed_uefi)
                    import zipfile
                    with zipfile.ZipFile(zpath, 'r') as zf:
                        in_sums = zf.read(f'{phb.bundle_stem(ver, os_name)}/{prebuilt.SUMS_NAME}')
                    if dist_sums_bytes and in_sums != dist_sums_bytes:
                        problems.append(f'{zname}: embedded PREBUILT-SHA256SUMS differs from DIST_DIR/PREBUILT-SHA256SUMS')
                except Exception as exc:  # noqa: BLE001
                    problems.append(f'{zname}: {exc}')
        finally:
            phb.update_package.PACK_ABI = orig_pack_abi

    label = 'G6 host launchers (install.sh & install.cmd syntax + W-385 slot-B safety'
    if bundles_dir is not None:
        label += ' + per-OS .zip bundles'
    label += ')'
    return [label], problems


def gate_g7_privacy_and_blob_guard(rel):
    """G7: prebuilt.verify_clean_prebuilt(DIST_DIR, installer=True) + guard.Guard() across launchers and standalone packs."""
    from unittest import mock
    problems = []
    seen_guard = {}
    real_read_archive = prebuilt.read_archive
    by_path = {rel.dist / fname: rel.archives[role] for role, fname in prebuilt.ARCHIVE_NAMES.items() if role in rel.archives}

    def cached_read_archive(path, violations=None):
        resolved = Path(path).resolve()
        if resolved in by_path:
            return by_path[resolved]
        return real_read_archive(path, violations)

    real_guard_cls = guard.Guard

    class CachedGuard(real_guard_cls):
        def __init__(self):
            super().__init__()
            cached_allow = self.scan.load_allow()
            self.scan.load_allow = lambda: cached_allow

        def member(self, name, data, inside=()):
            key = (PurePosixPath(name).name.lower(), len(data), sha256_bytes(data))
            if not inside and not any(tok in name.lower() for tok in guard.NAMES) and key in seen_guard:
                return seen_guard[key]
            res = super().member(name, data, inside)
            if not inside:
                seen_guard[key] = res
            return res

        def installer(self, image, sums):
            if Path(image).resolve() == rel.installer_path.resolve():
                found = []
                listed = rel.files.get('opt/piano/prebuilt.sha256', b'').decode('utf-8', 'replace').splitlines()
                want = [ln for ln in Path(sums).read_text().splitlines() if not ln.endswith('  ' + Path(image).name)]
                if listed != want:
                    found.append('made for other archives than these')
                for fname, fdata in rel.files.items():
                    if fname.startswith(guard.FIRMWARE):
                        found.append(f'{fname!r}: firmware, which the environment takes from the tablet\'s own Android')
                    if sha256_bytes(fdata) in self.vendor.get(len(fdata), ()):
                        found.append(f'{fname!r}: a vendor firmware file')
                    if fname.startswith('opt/piano/') or (fname.startswith('etc/') and not fname.startswith('etc/ssl/')) or fname == 'init':
                        rules = (
                            self.repository(fname.removeprefix(guard.SOURCES), fdata) or ()
                            if fname.startswith(guard.SOURCES)
                            else self.personal(fname, fdata)
                        )
                        found += [f'{fname!r}: {rule}' for rule in rules]
                return found
            return super().installer(image, sums)

    scanner = CachedGuard()
    orig_mod = prebuilt._module

    def patched_mod(name, relative):
        if name == 'release_guard':
            return types.SimpleNamespace(Guard=lambda: scanner)
        return orig_mod(name, relative)

    try:
        with mock.patch.object(prebuilt, 'read_archive', cached_read_archive), \
                mock.patch.object(prebuilt, '_module', patched_mod):
            prebuilt.verify_clean_prebuilt(rel.dist, installer=True)
    except (OSError, ValueError) as exc:
        problems.append(str(exc))

    covered = {prebuilt.MANIFEST_NAME, prebuilt.SUMS_NAME, prebuilt.INSTALLER_NAME, *prebuilt.ARCHIVE_NAMES.values()}
    for item in sorted(rel.dist.iterdir()):
        if item.name in covered or item.name.startswith('.'):
            continue
        if item.is_file():
            data = item.read_bytes()
            problems.extend(f'{item.name}: {p}' for p in scanner.member(item.name, data))
            if item.name.endswith('.tar.gz'):
                try:
                    with tarfile.open(item, 'r:gz') as tar:
                        for member in tar.getmembers():
                            if member.isfile():
                                mdata = tar.extractfile(member).read()
                                problems.extend(f'{item.name}: {p}' for p in scanner.member(member.name, mdata, (item.name,)))
                except (OSError, tarfile.TarError) as exc:
                    problems.append(f'{item.name}: unreadable tar.gz archive: {exc}')
    return ['G7 privacy, PII & Apple/vendor blob guard across DIST_DIR'], problems


def run_part_a(rel, kc_path=None, bundles_dir=None):
    """Execute all 7 gates (12 historical pitfall checks) against UnpackedRelease."""
    gates = [
        ('G1', 'initramfs metadata & SHA-256 consistency (W-395)', lambda: gate_g1_initramfs_metadata(rel)),
        ('G2', 'installer.img mandatory tools, modules & lo bring-up (W-366/W-367)', lambda: gate_g2_runtime_tools_and_modules(rel)),
        ('G3', 'BOE & CSOT touch Y-inversion & zero override residue (ccd06d4bf2)', lambda: gate_g3_touch_y_inversion(rel)),
        ('G4', 'cross-kext symbols & 26C91 Boot KC / DirectMetal ABI v6', lambda: gate_g4_cross_kext_and_gpu_abi(rel, kc_path)),
        ('G5', 'userland SHA256SUMS, camera sysext pre-trust, wallpaper & lp-sip0 (W-378/379/384)', lambda: gate_g5_userland_camera_wallpaper_sip(rel)),
        ('G6', 'host launcher syntax & Slot-B protection (W-385)', lambda: gate_g6_host_launchers(rel, bundles_dir=bundles_dir)),
        ('G7', 'privacy & Apple/vendor blob guard', lambda: gate_g7_privacy_and_blob_guard(rel)),
    ]
    results = []
    subcheck_count = 0
    for gid, title, fn in gates:
        t0 = time.monotonic()
        checks, problems = fn()
        subcheck_count += len(checks)
        results.append(dict(
            id=gid,
            title=title,
            subchecks=checks,
            ok=not problems,
            problems=problems,
            elapsed_s=round(time.monotonic() - t0, 3),
        ))
    return results, subcheck_count


# ---------------------------------------------------------------------------
# Part B: Local Mock HTTP Server & Subprocess Virtual Tablet Simulator
# ---------------------------------------------------------------------------

class _VirtualHTTPHandler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, _fmt, *_args):
        return

    def _dispatch(self, send_body):
        srv = self.server
        orig_url = self.headers.get('X-Orig-Url', '')
        parsed = urllib.parse.urlsplit(orig_url)
        host = (parsed.hostname or '').lower()
        path = parsed.path
        bypass = self.headers.get('X-Bypass-Proxy') == '1'
        with srv.lock:
            srv.requests.append(dict(
                method=self.command,
                host=host,
                url=orig_url,
                path=path,
                range=self.headers.get('Range', ''),
                bypass_proxy=bypass,
            ))

        if srv.fault_china_zero_proxy and host in ('github.com', 'raw.githubusercontent.com', 'api.github.com'):
            self.send_response(504)
            self.send_header('Content-Length', '0')
            self.send_header('Connection', 'close')
            self.end_headers()
            return

        effective_url = orig_url
        if host in ('ghfast.top', 'gh-proxy.com', 'ghproxy.net'):
            inner = path.lstrip('/')
            if inner.startswith(('https://', 'http://')):
                effective_url = inner
                parsed = urllib.parse.urlsplit(effective_url)
                host = (parsed.hostname or '').lower()
                path = parsed.path

        if host == 'github.com' and path.rstrip('/').endswith('/releases/latest'):
            latest = srv.latest_version()
            if latest:
                self.send_response(302)
                self.send_header('Location', f'https://github.com/lenzhang/UniXNU-xiaomipad8pro/releases/tag/v{latest}')
                self.send_header('Content-Length', '0')
                self.send_header('Connection', 'close')
                self.end_headers()
                return

        payload = srv.resolve_payload(host, path, effective_url)
        if payload is None:
            self.send_response(404)
            self.send_header('Content-Length', '0')
            self.send_header('Connection', 'close')
            self.end_headers()
            return

        total = len(payload)
        range_hdr = self.headers.get('Range')
        if range_hdr and (m := re.fullmatch(r'bytes=(\d+)-(\d*)', range_hdr.strip())):
            start = int(m[1])
            end = int(m[2]) if m[2] else total - 1
            if start >= total:
                self.send_response(416)
                self.send_header('Content-Range', f'bytes */{total}')
                self.send_header('Content-Length', '0')
                self.send_header('Connection', 'close')
                self.end_headers()
                return
            end = min(end, total - 1)
            chunk = payload[start:end + 1]
            self.send_response(206)
            self.send_header('Content-Type', 'application/octet-stream')
            self.send_header('Content-Range', f'bytes {start}-{end}/{total}')
            self.send_header('Content-Length', str(len(chunk)))
            self.send_header('Connection', 'close')
            self.end_headers()
            if send_body:
                self.wfile.write(chunk)
            return

        self.send_response(200)
        self.send_header('Content-Type', 'application/octet-stream')
        self.send_header('Content-Length', str(total))
        self.send_header('Connection', 'close')
        self.end_headers()
        if send_body:
            self.wfile.write(payload)

    def do_HEAD(self):
        self._dispatch(False)

    def do_GET(self):
        self._dispatch(True)


class MockReleaseNetwork:
    """Loopback HTTP server simulating github.com, api.github.com, raw.githubusercontent.com, ghfast.top and Apple CDN."""

    def __init__(self, releases_by_ver, uefi_blobs=None, apple_blobs=None):
        self.releases_by_ver = dict(releases_by_ver)  # {'1.1.0': Path(dist), '1.0.0': Path(prev)}
        self.uefi_blobs = dict(uefi_blobs or {})
        self.apple_blobs = dict(apple_blobs or {})
        self.httpd = ThreadingHTTPServer(('127.0.0.1', 0), _VirtualHTTPHandler)
        self.httpd.lock = threading.Lock()
        self.httpd.requests = []
        self.httpd.fault_china_zero_proxy = False
        self.httpd.resolve_payload = self._resolve_payload
        self.httpd.latest_version = self._latest_version
        self.port = self.httpd.server_address[1]
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)

    def __enter__(self):
        self.thread.start()
        return self

    def __exit__(self, *_exc):
        self.httpd.shutdown()
        self.httpd.server_close()
        self.thread.join(timeout=5)

    def clear_requests(self):
        with self.httpd.lock:
            self.httpd.requests.clear()

    def snapshot_requests(self):
        with self.httpd.lock:
            return list(self.httpd.requests)

    def _latest_version(self):
        if not self.releases_by_ver:
            return None
        def key(ver):
            nums = [int(x) for x in re.findall(r'\d+', ver)[:3]]
            return tuple(nums + [0] * (3 - len(nums)))
        return max(self.releases_by_ver, key=key)

    def _releases_api_json(self):
        entries = []
        for ver, folder in sorted(self.releases_by_ver.items()):
            base = f'https://github.com/lenzhang/UniXNU-xiaomipad8pro/releases/download/v{ver}'
            assets = []
            for name in (prebuilt.SUMS_NAME, prebuilt.MANIFEST_NAME, prebuilt.INSTALLER_NAME, *prebuilt.ARCHIVE_NAMES.values()):
                if (Path(folder) / name).is_file():
                    assets.append(dict(name=name, browser_download_url=f'{base}/{name}'))
            entries.append(dict(tag_name=f'v{ver}', draft=False, prerelease=True, assets=assets))
        return json.dumps(entries).encode('utf-8')

    def _resolve_payload(self, host, path, full_url):
        if host == 'api.github.com' and path.endswith('/releases'):
            return self._releases_api_json()
        if host == 'github.com':
            m = re.search(r'/releases/download/v([^/]+)/([^/?#]+)$', path)
            if m:
                ver, fname = m[1], m[2]
                folder = self.releases_by_ver.get(ver)
                if folder and (Path(folder) / fname).is_file():
                    return (Path(folder) / fname).read_bytes()
        if host == 'raw.githubusercontent.com':
            if path.endswith('/main/VERSION') and (latest := self._latest_version()):
                return f'{latest}\n'.encode('utf-8')
            if full_url in self.uefi_blobs:
                return self.uefi_blobs[full_url]
            if path in self.uefi_blobs:
                return self.uefi_blobs[path]
        if host in ('apple.com', 'cdn-apple.com') or host.endswith(('.apple.com', '.cdn-apple.com')):
            if full_url in self.apple_blobs:
                return self.apple_blobs[full_url]
            if path in self.apple_blobs:
                return self.apple_blobs[path]
            return b'APPLE-CDN-STUB-OK'
        return None


def _run_sim_subprocess(runtime_root, payload):
    """Run one virtual-tablet operation in a clean Python subprocess importing from runtime_root/opt/piano/src."""
    payload = dict(payload)
    payload.setdefault('unpack_cache_root', str(Path(runtime_root).parent / 'shared-unpack-cache'))
    env = {k: v for k, v in os.environ.items() if k not in ('http_proxy', 'https_proxy', 'HTTP_PROXY', 'HTTPS_PROXY')}
    installer_src = Path(runtime_root) / 'opt/piano/src/tooling/installer'
    repo_src = Path(runtime_root) / 'opt/piano/src'
    env['PYTHONPATH'] = os.pathsep.join([
        str(installer_src),
        str(repo_src),
        str(REPO / 'tooling/installer/tests'),
        str(REPO / 'tooling/persist'),
    ])
    env['PYTHONDONTWRITEBYTECODE'] = '1'
    with tempfile.NamedTemporaryFile('w', suffix='.json', delete=False) as tf:
        json.dump(payload, tf)
        spec_path = Path(tf.name)
    out_path = spec_path.with_suffix('.out.json')
    try:
        done = subprocess.run(
            [sys.executable, '-B', str(Path(__file__).resolve()), '--_sim-worker', str(spec_path), str(out_path)],
            env=env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        result = json.loads(out_path.read_text()) if out_path.is_file() else {}
        result.setdefault('returncode', done.returncode)
        result.setdefault('stdout', done.stdout[-1500:])
        result.setdefault('stderr', done.stderr[-1500:])
        if done.returncode != 0 and 'error' not in result:
            result['error'] = (done.stderr or done.stdout or f'worker exited {done.returncode}').strip()[-800:]
        return result
    finally:
        spec_path.unlink(missing_ok=True)
        out_path.unlink(missing_ok=True)


# --- Worker implementation (runs inside clean subprocess per booted initramfs) ---

SIM_BOOT_BYTES = 4 << 20
SIM_SYSTEM_UUID = 'A1F403C5-3F35-493E-9265-223E2549ECF9'
SIM_PREBOOT_UUID = 'E1E30F61-F6D6-4E1E-9F2D-1D3E5A0B9C11'
SIM_DATA_UUID = '8748FE31-7E7F-4BFA-A7E2-7A4F5E14D0F6'
SIM_COMMIT_BLOCK = 900


def _worker_install_url_router(mock_port, drop_github_zero_proxy=False):
    """Route HTTPS requests inside the virtual tablet process through MockReleaseNetwork on 127.0.0.1:mock_port."""
    real_http_open = urllib.request.build_opener(urllib.request.ProxyHandler({})).open

    def open_routed(req, timeout=30, bypass_proxy=False):
        if isinstance(req, str):
            orig_url = req
            method = 'GET'
            hdrs = {}
            data = None
        else:
            orig_url = req.full_url
            method = req.get_method()
            hdrs = dict(req.header_items())
            data = req.data
        parsed = urllib.parse.urlsplit(orig_url)
        host = (parsed.hostname or '').lower()
        if drop_github_zero_proxy and host in ('github.com', 'raw.githubusercontent.com', 'api.github.com'):
            raise TimeoutError(f'simulated zero-proxy TCP timeout to {host}')
        local_url = f'http://127.0.0.1:{mock_port}{parsed.path or "/"}'
        if parsed.query:
            local_url += '?' + parsed.query
        forwarded = {k: v for k, v in hdrs.items() if k.lower() != 'host'}
        forwarded['X-Orig-Url'] = orig_url
        forwarded['X-Bypass-Proxy'] = '1' if bypass_proxy else '0'
        proxy_req = urllib.request.Request(local_url, data=data, headers=forwarded, method=method)
        resp = real_http_open(proxy_req, timeout=timeout)
        resp.geturl = lambda: orig_url
        resp.url = orig_url
        return resp

    class _RoutedOpener:
        def __init__(self, bypass=False):
            self.bypass = bypass

        def open(self, fullurl, data=None, timeout=30):
            if isinstance(fullurl, str):
                fullurl = urllib.request.Request(fullurl, data=data)
            elif data is not None:
                fullurl.data = data
            return open_routed(fullurl, timeout=timeout, bypass_proxy=self.bypass)

    def fake_build_opener(*handlers):
        bypass = any(isinstance(h, urllib.request.ProxyHandler) and not getattr(h, 'proxies', {'x': 1}) for h in handlers)
        return _RoutedOpener(bypass=bypass)

    urllib.request.urlopen = lambda url, data=None, timeout=30, **_kw: _RoutedOpener(False).open(url, data=data, timeout=timeout)
    urllib.request.build_opener = fake_build_opener


def _worker_make_android_boot(hook_mod, output_path, patch='2026-02-01', rollback=7, banner=b'Linux version 6.6.77-android15 '):
    pack = hook_mod['pack']
    size = 64 << 10
    k = bytearray(b'\x5a' * size)
    k[4096:4096 + len(banner)] = banner
    k[:2] = b'MZ'
    struct.pack_into('<I', k, 4, 0x14000000 | 32)
    struct.pack_into('<QQ', k, 16, size + 8192, 0)
    k[56:60] = b'ARMd'
    ramdisk = b'RAMDISK' * 64
    hdr = bytearray(pack.PAGE)
    hdr[:8] = b'ANDROID!'
    struct.pack_into('<4I', hdr, 8, len(k), len(ramdisk), 0x1234, pack.V4_HEADER_SIZE)
    struct.pack_into('<I', hdr, 40, 4)
    v4_img = bytes(hdr) + bytes(k) + bytes(-len(k) % pack.PAGE) + ramdisk + bytes(-len(ramdisk) % pack.PAGE)
    avb = dict(
        rollback_index=rollback,
        props={
            'com.android.build.boot.os_version': '16',
            'com.android.build.boot.security_patch': patch,
        },
    )
    return hook_mod['seal_boot_image'](v4_img, avb, output_path, capacity=SIM_BOOT_BYTES)


def _worker_make_uefi_v4(hook_mod):
    pack = hook_mod['pack']
    body = b'UEFI' * 20000
    hdr = bytearray(pack.PAGE)
    hdr[:8] = b'ANDROID!'
    struct.pack_into('<4I', hdr, 8, len(body), 0, 0x1234, pack.V4_HEADER_SIZE)
    struct.pack_into('<I', hdr, 40, 4)
    return bytes(hdr) + body + bytes(-len(body) % pack.PAGE)


def make_arm64_elf_mdt_stub(payload):
    hdr = bytearray(64)
    hdr[:6] = b'\x7fELF\x02\x01'
    hdr[6] = 1
    struct.pack_into('<HHIQQQIHHHHHH', hdr, 16, 2, EM_AARCH64, 1, 0, 64, 0, 0, 64, 56, 1, 64, 0, 0)
    phdr = struct.pack('<II6Q', 1, 5, 120, 0x9c300000, 0x9c300000, len(payload), len(payload), 0x1000)
    return bytes(hdr) + phdr + payload


def _fsm_crc16(data):
    crc = 0
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1 ^ 0xA001) if (crc & 1) else (crc >> 1)
    return crc


def make_valid_fsm_stub(payload):
    body = struct.pack('<H', 0) + payload   # 0 descriptors + payload
    total = 26 + len(body)
    header_prefix = b'FOURSEMI-PRESET-V1'.ljust(22, b'\0')
    return header_prefix + struct.pack('<HH', total, _fsm_crc16(body)) + body


class _VirtualSystem:
    def __init__(self, fd):
        data = os.pread(fd, 64, SIM_COMMIT_BLOCK * PAGE).rstrip(b'\0').decode('ascii', 'replace')
        self.installed = {0: data[:36].strip(), 2: SIM_PREBOOT_UUID}
        self.xid = int(data[36:] or 0)

    def system(self, volumes):
        return volumes

    def set_aside(self, sizes):
        return [(1000, size) for size in sizes]

    def free_runs(self):
        return [(1000, (20 << 30) // PAGE)]


def _worker_run(spec):
    """Execute a virtual-tablet scenario inside the isolated child process using unpacked installer.img code."""
    from unittest import mock
    runtime_root = Path(spec['runtime_root'])
    # The fixtures put this checkout's installer first in sys.path. A release before slots.py (1.0.0, the state an upgrade starts from)
    # needs it; of a later one the packed modules are imported before the fixtures, and are the ones that run.
    packed = (runtime_root / 'opt/piano/src/tooling/installer/slots.py').is_file()
    if not packed:
        import disks
    import assembly
    import environment
    import identity
    from local import LocalFastboot, LocalSerial
    import macos_release
    import menu_config
    import network
    import release_files
    import slots
    import stock_firmware
    import tablet
    import touch
    import transfer
    from tooling.persist.volumes.installation import Window

    if packed:
        path = list(sys.path)
        import disks
        import tablet_files  # noqa: F401
        import test_slots  # noqa: F401
        sys.path[:] = path
        for module in (assembly, slots, stock_firmware, tablet, transfer):
            assert Path(module.__file__).resolve().is_relative_to(runtime_root.resolve()), f'{module.__file__} is not the packed one'

    tablet_root = Path(spec['tablet_root'])
    mock_port = int(spec['mock_port'])
    zero_proxy_fault = bool(spec.get('zero_proxy_fault', False))

    _worker_install_url_router(mock_port, drop_github_zero_proxy=zero_proxy_fault)
    transfer.PROBE_TRIES = 1
    transfer.PROBE_TIMEOUT = 2
    transfer.apple_aea.RETRIES = 1
    transfer.apple_aea.time.sleep = lambda *_: None
    network.RELEASE_TIMEOUT = 2

    # Populate booted initramfs files (/etc/piano-installer.json, /opt/piano/release.json, /opt/piano/prebuilt.sha256, /proc/cmdline)
    for rel in ('etc/piano-installer.json', 'opt/piano/release.json', 'opt/piano/prebuilt.sha256'):
        src = runtime_root / rel
        if src.is_file():
            dst = tablet_root / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(src, dst)
    (tablet_root / 'proc').mkdir(parents=True, exist_ok=True)
    (tablet_root / 'run/piano').mkdir(parents=True, exist_ok=True)
    cmdline = spec['cmdline'].strip()
    (tablet_root / 'proc/cmdline').write_text(cmdline + '\n')
    (tablet_root / 'run/piano/abl-cmdline').write_text(cmdline + '\n')
    if spec.get('other_build'):
        # This environment is another build of its version than the release has, made with other archives (feedback f1a92d08).
        for rel in ('proc/cmdline', 'run/piano/abl-cmdline'):
            (tablet_root / rel).write_text(re.sub(r'(piano[.]initrd_sha256=)[0-9a-f]{64}', r'\g<1>' + '9' * 64, cmdline) + '\n')
        own_sums = tablet_root / 'opt/piano/prebuilt.sha256'
        own_sums.write_text(re.sub(r'(?m)^[0-9a-f]{64}', '9' * 64, own_sums.read_text()))

    tablet.RELEASE = tablet_root / 'opt/piano/release.json'
    assembly.SUMS = tablet_root / 'opt/piano/prebuilt.sha256'
    transfer.BUILT_IN_SUMS = tablet_root / 'opt/piano/prebuilt.sha256'

    real_run_path = runpy.run_path

    def patched_run_path(path_str, *a, **kw):
        mod = real_run_path(path_str, *a, **kw)
        if Path(path_str).name == 'boot-hook.py':
            mod['pack'].BOOT_PARTITION = SIM_BOOT_BYTES
            for fn_name in ('seal_boot_image', 'hook_boot_image', 'seal_standalone_boot'):
                fn = mod.get(fn_name)
                if fn and fn.__defaults__:
                    fn.__defaults__ = tuple(
                        SIM_BOOT_BYTES if v == 100663296 else v for v in fn.__defaults__
                    )
        return mod

    runpy.run_path = patched_run_path
    tablet.runpy.run_path = patched_run_path
    hook_mod = patched_run_path(str(tablet.HOOK_TOOL))
    uefi_v4_bytes = _worker_make_uefi_v4(hook_mod)

    action = spec['action']
    if action == 'sim6_network':
        for k in ('http_proxy', 'https_proxy', 'HTTP_PROXY', 'HTTPS_PROXY'):
            os.environ[k] = ''
        work = Path(tempfile.mkdtemp(prefix='sim6-', dir=tablet_root))
        meta = json.loads((tablet_root / 'etc/piano-installer.json').read_text())
        rel_doc = json.loads((tablet_root / 'opt/piano/release.json').read_text())
        # 1) Pinned prebuilt archives via transfer.prebuilt -> must fall back to ghfast.top and pass SHA-256
        prog = transfer.Progress(None, 'download', 0)
        cache = work / 'prebuilt'
        names = [prebuilt.ARCHIVE_NAMES[r] for r in ('kernel', 'kexts', 'setup')]
        transfer.prebuilt(rel_doc['assets'], tablet_root / 'opt/piano/prebuilt.sha256', cache, names, prog)
        # 2) Pinned installer.img self-download -> must fall back to ghfast.top
        img_dest = work / 'installer.img'
        want_img_sha = spec['installer_sha256']
        transfer.get(meta['url'], img_dest, transfer.Progress(None, 'download', 0), want_img_sha)
        # 3) Pinned raw.githubusercontent.com UEFI modules -> must fall back to ghfast.top with sticky mirror preference
        if hasattr(transfer, 'reset_sticky_mirrors'):
            transfer.reset_sticky_mirrors()
        uefi_blob = spec['uefi_test_blob'].encode('utf-8')
        uefi_sha = sha256_bytes(uefi_blob)
        uefi_url = 'https://raw.githubusercontent.com/lenzhang/piano-uefi-test/main/DxeDriver.efi'
        rel_stub = types.SimpleNamespace(shell=None, progress=None, published=None, status=lambda *_: None)
        fetched_uefi = assembly.published(rel_stub, work / 'uefi-cache-1', [(uefi_url, uefi_sha, len(uefi_blob))])
        assert fetched_uefi == [uefi_blob]
        if hasattr(transfer, 'reset_sticky_mirrors'):
            assert transfer.mirror_urls(uefi_url, allow_mirrors=True)[0].startswith('https://ghfast.top/')
        fetched_uefi_2 = assembly.published(rel_stub, work / 'uefi-cache-2', [(uefi_url, uefi_sha, len(uefi_blob))])
        assert fetched_uefi_2 == [uefi_blob]
        # 4) Direct Apple CDN fetch via apple_aea.open_apple -> must succeed with HTTP 200
        apple_req = urllib.request.Request('https://updates.cdn-apple.com/2026/ipsw/test.ipsw')
        with transfer.apple_aea.open_apple(apple_req, timeout=5) as resp:
            apple_body = resp.read()
        assert apple_body == b'APPLE-CDN-STUB-OK'

        # 5) Probe release discovery & PREBUILT-SHA256SUMS under zero-proxy GitHub block
        gaps = []
        try:
            found_rel = network.latest_release()
            if not found_rel or found_rel.get('version') != rel_doc.get('version'):
                gaps.append(f'network.py:latest_release returned {found_rel!r}, expected version {rel_doc.get("version")!r}')
        except Exception as exc:  # noqa: BLE001
            gaps.append(
                f'network.py:latest_release ({network.RELEASES_API}) failed under zero-proxy GitHub block: {type(exc).__name__}: {exc}'
            )
        sums_url = f"{rel_doc['assets']}/{prebuilt.SUMS_NAME}"

        def check_sums(part):
            parsed = transfer.parse_sha256sums(Path(part).read_text(encoding='utf-8', errors='replace'))
            if 'installer.img' not in parsed:
                raise ValueError('PREBUILT-SHA256SUMS lists no installer.img')
        check_sums.verified = True

        try:
            transfer.download(sums_url, work / 'sums.txt', transfer.Progress(None, 'download', 0), check_sums)
        except Exception as exc:  # noqa: BLE001
            gaps.append(
                f'environment.py:update_installer sums_url ({sums_url}) failed under zero-proxy GitHub block: '
                f'{type(exc).__name__}: {exc}'
            )
        return dict(ok=True, zero_proxy_gaps=gaps)

    # Initialize or reopen persistent virtual tablet state in tablet_root
    for d in ('dev/disk/by-partlabel', 'store', 'opt/piano'):
        (tablet_root / d).mkdir(parents=True, exist_ok=True)
    disk_path = tablet_root / 'store/lun0'
    if not disk_path.is_file():
        disk_kind = spec.get('disk_kind', '512gb')
        if disk_kind == '256gb_64entry':
            disks.factory_disk_64(disk_path)
        elif disk_kind == '1tb':
            disks.factory_disk(disk_path, blocks=257933312)
        else:
            disks.factory_disk(disk_path)
        for name in tablet.TRIPLET:
            p = tablet_root / 'dev/disk/by-partlabel' / name
            if name == 'boot_a':
                _worker_make_android_boot(hook_mod, p)
            else:
                hook_mod['seal_boot_image'](
                    (name + '-stock-payload').encode() * 64,
                    dict(
                        rollback_index=7,
                        props={
                            f'com.android.build.{name[:-2]}.os_version': '16',
                            f'com.android.build.{name[:-2]}.security_patch': '2026-02-01',
                        },
                    ),
                    p,
                    capacity=SIM_BOOT_BYTES,
                )
        _worker_make_android_boot(hook_mod, tablet_root / 'dev/disk/by-partlabel/boot_b')

    if spec.get('corrupt_boot_a') == 'magisk':
        raw_ba = bytearray((tablet_root / 'dev/disk/by-partlabel/boot_a').read_bytes())
        raw_ba[4200] ^= 0xFF
        (tablet_root / 'dev/disk/by-partlabel/boot_a').write_bytes(bytes(raw_ba))
        if spec.get('remove_boot_b'):
            (tablet_root / 'dev/disk/by-partlabel/boot_b').unlink(missing_ok=True)

    # Power supply sysfs (85%, charging)
    for sname, sfiles in (
        ('battery', dict(type='Battery', capacity=85, status='Charging')),
        ('usb', dict(type='USB', online=1)),
    ):
        sdir = tablet_root / 'sys/class/power_supply' / sname
        sdir.mkdir(parents=True, exist_ok=True)
        for k, v in sfiles.items():
            (sdir / k).write_text(f'{v}\n')

    class VirtualTabletState:
        def __init__(self):
            self.root = tablet_root
            self.disk = disk_path
            self.table = None
            self.log = []
            self.self_image_calls = []
            vb_a = (self.root / 'dev/disk/by-partlabel/vendor_boot_a').read_bytes()
            sz = min(PAGE, len(vb_a))
            vb_want = f'{sz}:5a17:{sha256_bytes(bytes.fromhex("5a17") + vb_a[:sz])}'
            android_slot = spec.get('android_slot', 'a')
            active_slot = spec.get('active_slot', 'a')
            self.active_slot = active_slot
            self.slots = f'SLOTS active={active_slot} android={android_slot} vendor_boot_a={vb_want}'
            had_userdata = self.data('userdata').exists()
            self.sysfs()
            if not had_userdata:
                self.data('userdata').write_bytes(b'hyperos-userdata-intact')

        @property
        def parts(self):
            if self.table is None:
                self.table = {p['name']: p for p in disks.Gpt(self.disk).parts()}
            return self.table

        def data(self, name):
            return self.root / f'store/{self.parts[name]["first"]}'

        def boot(self, name='boot_a'):
            return (self.root / 'dev/disk/by-partlabel' / name).read_bytes()

        def files(self, name='esp'):
            store = self.data(name)
            if not store.is_dir():
                return {}
            return {
                p.relative_to(store).as_posix(): p.read_bytes()
                for p in sorted(store.rglob('*'))
                if p.is_file()
            }

        def make_system(self, uuid_str, xid=7):
            with self.data('macos_data').open('r+b') as stream:
                os.pwrite(stream.fileno(), f'{uuid_str:36}{xid}'.encode().ljust(64, b'\0'), SIM_COMMIT_BLOCK * PAGE)

        def sysfs(self):
            for mnt in ('setup-esp', 'setup-shared', 'setup-linux', 'piano/esp-ro'):
                mp = self.root / 'run' / mnt
                if mp.is_symlink():
                    mp.unlink()
            block = self.root / 'sys/class/block'
            shutil.rmtree(block, ignore_errors=True)
            internal = self.root / 'dev/disk'
            internal.mkdir(parents=True, exist_ok=True)
            for link in internal.glob('internal*'):
                link.unlink()
            for name, part in self.parts.items():
                node = block / f'sda{part["number"]}'
                node.mkdir(parents=True)
                (node / 'uevent').write_text(f'DEVNAME=sda{part["number"]}\nPARTN={part["number"]}\nPARTNAME={name}\n')
                (node / 'start').write_text(f'{part["first"] * 8}\n')
                (node / 'size').write_text(f'{(part["last"] - part["first"] + 1) * 8}\n')
                store = self.data(name)
                if name in (
                    'userdata', 'macos_data', 'windows_data', 'windows_msr', 'windows_c',
                    'windows_winre', 'linux_rootfs', 'metadata',
                ) and not store.exists():
                    with store.open('wb') as stream:
                        stream.truncate(8 << 20)
                if name == 'macos_nvram' and not store.exists():
                    store.write_bytes(b'nvrm' * (2 << 20))
                for link in (internal / f'internal{part["number"]}', self.root / f'dev/sda{part["number"]}'):
                    link.unlink(missing_ok=True)
                    link.symlink_to(store)
            for bname, bnum in (('boot_a', 12), ('boot_b', 48), ('init_boot_a', 1), ('vendor_boot_a', 2)):
                if (self.root / 'dev/disk/by-partlabel' / bname).exists():
                    node = block / f'sde{bnum}'
                    node.mkdir(parents=True, exist_ok=True)
                    (node / 'uevent').write_text(f'DEVNAME=sde{bnum}\nPARTN={bnum}\nPARTNAME={bname}\n')
                    (node / 'size').write_text(f'{SIM_BOOT_BYTES // 512}\n')
                    dlink = self.root / 'dev' / f'sde{bnum}'
                    if not dlink.is_symlink():
                        dlink.symlink_to(f'disk/by-partlabel/{bname}')

    vt = VirtualTabletState()

    def run_packed_self_image(argv_words):
        script_path = runtime_root / 'bin/piano-self-image'
        code = script_path.read_text()
        code = code.replace("Path('/etc/piano-installer.json')", f"Path({str(tablet_root / 'etc/piano-installer.json')!r})")
        code = code.replace("Path('/proc/cmdline')", f"Path({str(tablet_root / 'proc/cmdline')!r})")
        done = subprocess.run(
            [sys.executable, '-B', '-c', code, *argv_words],
            capture_output=True,
            text=True,
        )
        vt.self_image_calls.append(dict(args=argv_words, returncode=done.returncode, stderr=done.stderr.strip()))
        return done

    class VirtualShell(LocalSerial):
        def __init__(self):
            super().__init__(vt.root)
            self.writable = False
            self.checked = []

        def run(self, command, timeout=600, quiet=False):
            m = re.fullmatch(r'if piano-self-image (\S+); then echo present; fi', command)
            if m:
                target_dir = shlex.split(m[1])[0]
                done = run_packed_self_image([target_dir])
                return 'present' if done.returncode == 0 else ''
            if command.startswith('piano-self-image '):
                words = shlex.split(command)[1:]
                done = run_packed_self_image(words)
                if done.returncode != 0:
                    raise RuntimeError(done.stderr.strip() or f'piano-self-image exited {done.returncode}')
                return done.stdout.strip()
            if command.startswith('mkdir -p /run/stock/'):
                part = command.split(';')[0].rsplit('/', 1)[1]
                self.path('/run/stock').mkdir(parents=True, exist_ok=True)
                link = self.path(f'/run/stock/{part}')
                if link.is_symlink() or link.exists():
                    link.unlink()
                link.symlink_to(vt.root / 'stock_fs' / part)
                return ''
            if command.startswith('umount /run/stock/'):
                link = self.path(command.split()[1].rstrip(';'))
                if link.is_symlink():
                    link.unlink()
                return ''
            if command.startswith('dmsetup ') or command.startswith('[ ! -e /dev/mapper/stock-'):
                return ''
            return '\n'.join(
                filter(None, (self.simple(shlex.split(part)) for part in re.split(r'\s*(?:;|&&)\s*', command)))
            ).strip()

        def simple(self, words):
            name = words[0]
            if words[:2] == ['installer-device', 'inspect']:
                mounts = ''.join(
                    f'/dev/sda35 /run/{p} vfat rw 0 0\n'
                    for p in ('setup-esp', 'setup-shared', 'piano/esp-ro')
                    if (vt.root / 'run' / p).is_symlink()
                )
                return (
                    f'MODEL=xiaomi,piano qcom,sm8750\n{vt.slots}\nTABLE\n'
                    + disks.report(vt.disk)
                    + '\nMOUNTS\nproc /proc proc rw 0 0\n'
                    + mounts
                )
            if words == ['piano-net', 'address']:
                return '020000000001'
            if words[:2] == ['installer-device', 'boot-info']:
                return '\n'.join(
                    f'{n} {len(vt.boot(n))}\n{sha256_bytes(vt.boot(n))}  /dev/disk/by-partlabel/{n}'
                    for n in tablet.TRIPLET
                )
            if words[:2] == ['installer-device', 'sensors']:
                (vt.root / 'run/sensors').mkdir(parents=True, exist_ok=True)
                (vt.root / 'run/sensors/persist.tar').write_bytes(b'registry')
                return 'SOC0'
            if words[:2] == ['installer-device', 'set-next-boot']:
                vt.log.append(['next-boot', words[2]])
                return ''
            if name == 'python3':
                vt.log.append(['mark-boot'])
                return 'boot_a marked'
            if name == 'blockdev':
                if words[1] in ('--setrw', '--setro') and words[2] == tablet.CFG['disk']:
                    self.writable = words[1] == '--setrw'
                return ''
            if name == 'sync':
                return ''
            if name == 'mkdir':
                point = self.path(words[-1])
                if not point.is_symlink():
                    point.mkdir(parents=True, exist_ok=True)
                return ''
            if name == 'fsck.fat':
                self.checked.append(words[2])
                return ''
            if name == 'mount':
                store, point = self.path(words[-2]).resolve(), self.path(words[-1])
                kind = store.with_name(store.name + '.kind')   # beside the volume: the installer may empty it
                if not kind.is_file() or kind.read_text() != words[2]:
                    raise RuntimeError(f'mount: {words[-2]}: wrong fs type')
                if point.exists() and not point.is_symlink():
                    point.rmdir()
                point.unlink(missing_ok=True)
                point.symlink_to(store)
                return ''
            if name == 'umount':
                self.path(words[1]).unlink(missing_ok=True)
                return ''
            if name in ('mkfs.fat', 'mkfs.hfsplus'):
                store = self.path(words[-1]).resolve()
                if store.is_dir():
                    shutil.rmtree(store)
                store.unlink(missing_ok=True)
                store.mkdir(parents=True)
                store.with_name(store.name + '.kind').write_text('vfat' if name == 'mkfs.fat' else 'hfsplus')
                vt.log.append([name])
                return ''
            if name == 'fsck.hfsplus' or words == ['||', ':'] or name == ':':
                return ''
            if name == 'blkdiscard':
                partition = next(n for n, p in vt.parts.items() if words[1] == f'/dev/sda{p["number"]}')
                store = vt.data(partition)
                if store.is_dir():
                    shutil.rmtree(store)
                store.with_name(store.name + '.kind').unlink(missing_ok=True)
                store.write_bytes(b'')
                vt.log.append(['erase', partition])
                return ''
            if name == 'sgdisk' and words[1].startswith('--backup='):
                self.path(words[1].split('=', 1)[1]).write_bytes(disks.report(vt.disk).encode())
                return ''
            if name == 'sgdisk' and words[1] == '--verify':
                return 'No problems found.'
            if name == 'sgdisk' or words[:2] == ['installer-device', 'write-table']:
                # An installer up to v1.3.11 names the disk last; gpt_write.py takes sgdisk's options alone.
                disks.Gpt(vt.disk).sgdisk(*(words[1:-1] if name == 'sgdisk' else words[2:]))
                vt.table = None
                vt.sysfs()
                vt.log.append(['table'])
                return ''
            raise AssertionError(f'unexpected virtual shell command: {shlex.join(words)}')

    class VirtualFastboot(LocalFastboot):
        def variable(self, name):
            if name == 'current-slot':
                return vt.active_slot
            if name == 'partition-size:boot_a':
                return hex(100663296)
            return super().variable(name)

        def flash(self, name, path):
            data = Path(path).read_bytes()
            target = vt.data(name) if name == 'macos_nvram' else vt.root / 'dev/disk/by-partlabel' / name
            target.write_bytes(data)
            vt.log.append(['flash', name])

    shell = VirtualShell()
    fb = VirtualFastboot(shell, tablet.CFG['disk'])

    class VirtualStoreWindow(Window):
        def installed(self, fd, *_):
            return _VirtualSystem(fd)

    root_records = [dict(path='/image/OS/sbin/launchd', cpu=1, subtype=2, filetype=2, hash_type=2, cdhash='11' * 20)]
    apple_tc = (
        assembly.struct.pack('<2I', 1, 8)
        + assembly.struct.pack('<I16sI', 2, b'apple' * 3 + b'!', 1)
        + bytes(24)
    )
    unpack_cache_root = Path(spec.get('unpack_cache_root') or (tablet_root / 'unpack-cache'))
    unpack_cache_root.mkdir(parents=True, exist_ok=True)

    def make_release(**kwargs):
        kwargs.setdefault('sums', tablet_root / 'opt/piano/prebuilt.sha256')
        return assembly.Release(**kwargs)

    def real_download_and_boot_tree(release, record, before=()):
        cache = release.out / 'prebuilt-cache'
        prog = transfer.started(release.progress, (), release.source, release.names, release.archive_sizes)
        if hasattr(assembly, 'archives'):
            assembly.archives(release, cache, prog, release.status)
        else:
            transfer.prebuilt(release.source, release.sums, cache, release.names, prog, release.status)
        output = release.out / 'build'
        work = release.out / 'work'
        shutil.rmtree(output, ignore_errors=True)
        shutil.rmtree(work, ignore_errors=True)
        output.mkdir(parents=True)
        work.mkdir(parents=True)
        unpack_fn = patched_run_path(str(assembly.PREBUILT))['unpack']
        archive_Map = patched_run_path(str(assembly.PREBUILT))['ARCHIVE_NAMES']
        folder_Map = patched_run_path(str(assembly.PREBUILT))['FOLDERS']
        for role in assembly.ROLES:
            arc_file = cache / archive_Map[role]
            slot = unpack_cache_root / f'{role}-{sha256_file(arc_file)[:16]}'
            if not (slot / folder_Map[role]).is_dir():
                tmp_slot = Path(tempfile.mkdtemp(dir=unpack_cache_root, prefix=f'.{role}-'))
                unpack_fn(cache, tmp_slot, (role,))
                try:
                    tmp_slot.rename(slot)
                except OSError:
                    shutil.rmtree(tmp_slot, ignore_errors=True)
            shutil.copytree(slot / folder_Map[role], output / folder_Map[role])
        setup_dir = output / 'setup'
        if not (setup_dir / release_files.UEFI).is_file():
            assert (setup_dir / release_files.RECIPE[0]).is_file() and (setup_dir / release_files.RECIPE[1]).is_file()
            (setup_dir / release_files.UEFI).write_bytes(uefi_v4_bytes)
        files = userland_seed.read(setup_dir / userland_seed.PACKAGE)
        prog_records = [dict(root_records[0], path='/usr/local/bin/piano-helper', cdhash='22' * 20)]
        kc_out = work / 'kernelcollection.bin'
        kc_out.write_bytes((output / 'kernel/kernel.macho').read_bytes()[:4096] + release.version.encode())
        seed = work / 'seed.img'
        seed.write_bytes(b'SEED' * 64)

        @contextmanager
        def fake_stock(_sh):
            yield types.SimpleNamespace()

        def fake_driver_files(_kc, _reader, _known, tree):
            p = tree / 'EFI/UniXNU/firmware/gpu.bin'
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(b'gpu-fw')

        with mock.patch.multiple(
            assembly,
            collection=lambda *_a: kc_out,
            driver_files=fake_driver_files,
            programs=lambda *_a: (files, prog_records),
        ), mock.patch.multiple(
            assembly.stock_firmware,
            stock=fake_stock,
            installed_set=lambda _r: dict(short_name='os3'),
        ):
            return assembly.boot_tree(release, output, work, record, seed, root_records, apple_tc, None, before)

    def sim_assemble(device, window, recipe, downloads, release):
        vol = lambda idx, u, g: dict(index=idx, name=str(idx), role=1, uuid=u, group=g, features=0)  # noqa: E731
        record = dict(
            isc=dict(volumes=[]),
            main=dict(offset=0, size=1, volumes=[
                vol(0, SIM_SYSTEM_UUID, SIM_DATA_UUID),
                vol(1, SIM_DATA_UUID, SIM_DATA_UUID),
                vol(2, SIM_PREBOOT_UUID, SIM_DATA_UUID),
            ]),
            store=vars(window),
        )
        record['boot'] = assembly.build_volumes.boot_properties(record)
        result = real_download_and_boot_tree(release, record)
        (result['esp'] / assembly.SCAN / 'disk.json').write_text(json.dumps(record, indent=2) + '\n')
        vt.make_system(SIM_SYSTEM_UUID)
        vt.log.append(['assemble', device])
        return result

    def sim_update(esp, installed, downloads, release):
        record = json.loads((Path(esp) / assembly.SCAN / 'disk.json').read_text())
        before = assembly.program_records(esp, installed)
        result = real_download_and_boot_tree(release, record, before)
        shutil.rmtree(result['esp'] / assembly.SCAN, ignore_errors=True)
        return result

    assembly_dict = dict(
        vars(assembly),
        Release=make_release,
        assemble=sim_assemble,
        update=sim_update,
        preflight=lambda: None,
        check_firmware=lambda shell: None,   # the simulated Android has no GPU files; test_builds.py has them
        store_window=lambda first, pages, part: VirtualStoreWindow(part.name, (first - part.first) * PAGE, pages, first),
    )

    if action == 'sim2_slot_b_and_os4_fw':
        # 1) Verify TabletInstaller refuses dual-boot install when android=='b' with 0 writes
        from test_android_files import row, super_image
        (vt.root / 'dev/disk/by-partlabel/super').write_bytes(
            super_image({'odm_a': [], 'odm_b': [(8, 2048)], 'vendor_a': [], 'vendor_b': [(16, 4096)]})
        )
        vt.slots = vt.slots.replace('android=a', 'android=b')
        refused_dual = False
        try:
            app_refuse = tablet.TabletInstaller(
                'install', 'android-macos', 'zh_CN', shell, fb, work=vt.root / 'work-refuse', assembly=assembly_dict
            )
            app_refuse.run()
        except ValueError as exc:
            refused_dual = 'Android is in slot B' in str(exc)
        assert refused_dual, 'dual-boot install on Slot B was not refused'
        assert vt.log == [], f'Slot-B refusal wrote to disk: {vt.log}'
        assert vt.data('userdata').read_bytes() == b'hyperos-userdata-intact'

        # 2) Verify cross-set HyperOS 4.0.5 vpu35_4v.mbn extraction from Slot B vendor_b/odm_b + KC PianoFw1 repin
        vpu_os3 = b'vpu35-os3-legacy-firmware'
        vpu_os4 = b'vpu35-os4.0.5-slot-b-firmware-payload'
        amp_shared = b'foursemi-amp-preset'
        os3_set = dict(id='os3.0.303', short_name='os3', files=[
            row('vpu35_4v.mbn', 'vendor_a:/vendor/firmware/vpu35_4v.mbn', vpu_os3, pin='video-vpu'),
            row('amp.fsm', 'odm_a:/odm/firmware/amp.fsm', amp_shared, pin='audio-preset'),
        ])
        os4_set = dict(id='os4.0.5', short_name='os4', files=[
            row('vpu35_4v.mbn', 'vendor_a:/vendor/firmware/vpu35_4v.mbn', vpu_os4, pin='video-vpu'),
            row('amp.fsm', 'odm_a:/odm/firmware/amp.fsm', amp_shared, pin='audio-preset'),
        ])
        for rel_p, body in (
            ('stock_fs/vendor_b/firmware/vpu35_4v.mbn', vpu_os4),
            ('stock_fs/odm_b/firmware/amp.fsm', amp_shared),
        ):
            p = vt.root / rel_p
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(body)
        fw = assembly.run_time_firmware
        kc_file = vt.root / 'kc-os3.bin'
        tree_out = vt.root / 'esp-fw-tree'
        kc_file.write_bytes(
            b'KCHEAD'
            + fw.PIN.pack(
                fw.MAGIC,
                b'PianoVideo/vpu35_4v.mbn\0'.ljust(fw.PATH_BYTES, b'\0'),
                len(vpu_os3),
                0,
                hashlib.sha256(vpu_os3).digest(),
            )
            + b'KCTAIL'
        )
        with mock.patch.object(stock_firmware, 'sets', lambda: [os3_set, os4_set]), stock_firmware.stock(shell) as reader:
            known = stock_firmware.installed_set(reader)
            assert known['id'] == 'os4.0.5', f'expected os4.0.5, got {known}'
            assembly.driver_files(kc_file, reader, known, tree_out)
        staged_vpu = (tree_out / fw.ESP_DIR / 'PianoVideo/vpu35_4v.mbn').read_bytes()
        assert staged_vpu == vpu_os4
        repinned = {p['path']: p for p in fw.kc_pins(kc_file)}['PianoVideo/vpu35_4v.mbn']
        assert (repinned['size'], repinned['sha256']) == (len(vpu_os4), sha256_bytes(vpu_os4))

        # 3) Also run standalone macOS install on the Slot-B tablet (after --fix-slot-a)
        spec['action'] = 'run_installer'
        spec['mode'] = 'install'
        spec['layout'] = 'macos'

    if action == 'sim7_minor_ota_and_slot_recovery':
        from test_android_files import super_image as make_lp_super
        import test_slots

        # --- Part 7A: Minor HyperOS 4 OTA (OS4.0.6+) vendor firmware with brand-new SHA-256 digests ---
        (vt.root / 'dev/disk/by-partlabel/super').write_bytes(
            make_lp_super({'odm_a': [(8, 2048)], 'odm_b': [], 'vendor_a': [(16, 4096)], 'vendor_b': []})
        )
        # Synthesize valid ELF/MDT vpu35_4v.mbn & gen80000_zap.mbn, valid FSM fs19xx.fsm, and brand-new gen80000_sqe.fw
        vpu_ota = make_arm64_elf_mdt_stub(b'OS406-MINOR-OTA-VPU35-4V-MBN-PAYLOAD' * 16)
        zap_ota = make_arm64_elf_mdt_stub(b'OS406-MINOR-OTA-ZAP-SHADER-PAYLOAD' * 8)
        sqe_ota = b'OS406-MINOR-OTA-SQE-MICROCODE-' * 16
        aqe_ota = b'OS406-MINOR-OTA-AQE-MICROCODE-' * 12
        gmu_ota = b'OS406-MINOR-OTA-GMU-FIRMWARE--' * 16
        boe_ota = b'OS406-MINOR-OTA-TOUCH-BOE-FW--' * 16
        csot_ota = b'OS406-MINOR-OTA-TOUCH-CSOT-FW-' * 16
        mcu_ota = b'OS406-MINOR-OTA-NANOSIC-MCU---' * 12
        fsm_ota = make_valid_fsm_stub(b'OS406-MINOR-OTA-FOURSEMI-PRESET' * 6)

        for rel_p, body in (
            ('stock_fs/odm_a/firmware/vpu35_4v.mbn', vpu_ota),
            ('stock_fs/odm_a/firmware/fs19xx.fsm', fsm_ota),
            ('stock_fs/odm_a/firmware/gen80000_zap.mbn', zap_ota),
            ('stock_fs/odm_a/firmware/novatek_nt36532_piano_fw_boe.bin', boe_ota),
            ('stock_fs/odm_a/firmware/novatek_nt36532_piano_fw_csot.bin', csot_ota),
            ('stock_fs/odm_a/firmware/MCU_Upgrade.bin', mcu_ota),
            ('stock_fs/vendor_a/firmware/gen80000_gmu.bin', gmu_ota),
            ('stock_fs/vendor_a/firmware/gen80000_sqe.fw', sqe_ota),
            ('stock_fs/vendor_a/firmware/gen80000_aqe.fw', aqe_ota),
            ('stock_fs/bluetooth_a/image/brhbtfw20.mbn', b'OS406-BT-RAMPATCH-' * 12),
        ):
            p = vt.root / rel_p
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(body)

        support_board = patched_run_path(str(runtime_root / 'opt/piano/src/tooling/build/support/collection.py'))['board']()
        support_fw = patched_run_path(str(runtime_root / 'opt/piano/src/tooling/build/support/firmware.py'))
        kc_embedded_names = [r['file'] for grp in support_board['GROUPS'].values() for r in grp.get('firmware', ())]
        inputs_dir = vt.root / 'ota-kc-inputs'

        fw = assembly.run_time_firmware
        kc_ota = vt.root / 'kc-os406.bin'
        esp_ota_tree = vt.root / 'esp-os406'
        kc_ota.write_bytes(
            b'KCHEAD'
            + fw.PIN.pack(fw.MAGIC, b'PianoVideo/vpu35_4v.mbn\0'.ljust(fw.PATH_BYTES, b'\0'), 2409160, 0, b'\x11' * 32)
            + b'KCMID'
            + fw.PIN.pack(fw.MAGIC, b'PianoAudio/fs19xx.fsm\0'.ljust(fw.PATH_BYTES, b'\0'), 4348, 0, b'\x22' * 32)
            + b'KCTAIL'
        )

        with stock_firmware.stock(shell) as reader:
            known = stock_firmware.installed_set(reader)
            assert known['id'] == 'os4.0.5', f'expected fallback to os4.0.5 on minor OTA, got {known}'
            collected = stock_firmware.collect(reader, known, kc_embedded_names)
            for name, data in collected.items():
                fp = inputs_dir / 'firmware' / name
                fp.parent.mkdir(parents=True, exist_ok=True)
                fp.write_bytes(data)
            fw_problems = support_fw['problems'](inputs_dir, list(support_board['GROUPS']))
            assert fw_problems == [], f'support/firmware.py rejected minor-OTA blobs: {fw_problems}'
            assembly.driver_files(kc_ota, reader, known, esp_ota_tree)

        assert (esp_ota_tree / fw.ESP_DIR / 'PianoVideo/vpu35_4v.mbn').read_bytes() == vpu_ota
        assert (esp_ota_tree / fw.ESP_DIR / 'PianoAudio/fs19xx.fsm').read_bytes() == fsm_ota
        repinned_ota = {p['path']: p for p in fw.kc_pins(kc_ota)}
        assert (repinned_ota['PianoVideo/vpu35_4v.mbn']['size'], repinned_ota['PianoVideo/vpu35_4v.mbn']['sha256']) == (
            len(vpu_ota), sha256_bytes(vpu_ota)
        )
        assert (repinned_ota['PianoAudio/fs19xx.fsm']['size'], repinned_ota['PianoAudio/fs19xx.fsm']['sha256']) == (
            len(fsm_ota), sha256_bytes(fsm_ota)
        )

        # A corrupt non-ELF vpu35_4v.mbn is not taken: the installation goes on without hardware video decoding
        (vt.root / 'stock_fs/odm_a/firmware/vpu35_4v.mbn').write_bytes(b'CORRUPT-NON-ELF-VPU' * 16)
        rejected_corrupt = False
        with stock_firmware.stock(shell) as reader:
            rejected_corrupt = stock_firmware.collect(reader, dict(known), ['PianoVideo/vpu35_4v.mbn']) == {}
        assert rejected_corrupt, 'corrupt non-ELF vpu35_4v.mbn was not rejected'
        (vt.root / 'stock_fs/odm_a/firmware/vpu35_4v.mbn').write_bytes(vpu_ota)

        # --- Part 7B: jepson's interrupted v1.0.0 GPT + erase:userdata + misc 0x56740AB0 (both subcases) ---
        class _CutAssemble(Exception):
            pass

        def abort_at_assemble(*_a, **_kw):
            raise _CutAssemble('simulated v1.0.0 68% failure at assemble:macos_data')

        v100_assembly = dict(assembly_dict, assemble=abort_at_assemble)

        def fake_sensor_v100(_text, stage, _reader):
            pack = stage / 'piano-sensors.pack'
            pack.write_bytes(b'sensors-pack')
            return pack

        @contextmanager
        def fake_stock_v100(_sh):
            yield None

        with mock.patch.object(tablet.sensors, 'build', fake_sensor_v100), \
                mock.patch.object(tablet.stock_firmware, 'stock', fake_stock_v100), \
                mock.patch('os.fsync'):
            app_v100 = tablet.TabletInstaller(
                'install', layout='android-macos', region='zh_CN', shell=shell, fastboot=fb,
                work=vt.root / 'work-v100', assembly=v100_assembly, sizes={'shared': 8},
            )
            try:
                app_v100.run()
            except _CutAssemble:
                pass

        # Drop macos_nvram from GPT (matching v1.0.0's exact GPT so v1.2.1 start(esp) returns None / resumed=False)
        if 'macos_nvram' in vt.parts:
            disks.Gpt(vt.disk).sgdisk(f'--delete={vt.parts["macos_nvram"]["number"]}')
            vt.table = None
            vt.sysfs()
        saved_v100 = json.loads((vt.data('esp') / tablet.STATE).read_text())
        assert 'erase:userdata' in saved_v100['completed']

        # Feedback 46f8f264: the packed slots.py finds a stock HyperOS 4 without a pending update in slot A.
        stock_images = vt.root / 'stock-hyperos4'
        stock_images.mkdir()
        found = slots.android(test_slots.write_images(stock_images, written='1', empty='b'), 'a')
        assert found == 'a', f'slots.py reports android={found} on a stock HyperOS 4 without a pending update'

        by_label = vt.root / 'dev/disk/by-partlabel'
        (by_label / 'misc').write_bytes(bytes(32 << 10) + struct.pack('<BIBB', 2, 0x56740AB0, slots.MERGING, 0) + bytes(57))
        vt.slots = vt.slots.replace('android=a', 'android=updating')

        def write_super_and_vbmeta(slot_a_whole):
            written = '1' if slot_a_whole else ({name: '1' for name in test_slots.PARTITIONS} | {'vendor': '2'})
            for s_name, ver in (('a', '1'), ('b', '2')):
                for img_name, pnames in (('vbmeta', ('vendor_dlkm', 'vendor')), ('vbmeta_system', ('system', 'product'))):
                    descs = [test_slots.hashtree(ver, n) for n in pnames]
                    if img_name == 'vbmeta':
                        descs.append(test_slots.hash_descriptor(ver))
                    (by_label / f'{img_name}_{s_name}').write_bytes(test_slots.vbmeta(descs))
            geo = struct.pack('<II32sIII', 0x616C4467, 52, b'', test_slots.METADATA, 3, test_slots.PAGE).ljust(test_slots.PAGE, b'\0')
            s_data = b''.join(n.encode().ljust(test_slots.PAGE, b'\0') for n in test_slots.PARTITIONS)
            s_trees = b''.join(
                test_slots.tree(written[n] if isinstance(written, dict) else written, n)
                for n in test_slots.PARTITIONS
            )
            (by_label / 'super').write_bytes(
                (bytes(test_slots.PAGE) + 2 * geo + test_slots.metadata('a') + test_slots.metadata('b')).ljust(
                    test_slots.FIRST * test_slots.PAGE, b'\0'
                ) + s_data + s_trees
            )
            assert slots.whole(lambda n: by_label / n, 'a') is slot_a_whole

        # Subcase 2b: slot A in super is NOT whole -> accurate bilingual recovery message (never "nothing written")
        write_super_and_vbmeta(slot_a_whole=False)
        vt.log.clear()
        got_unmerged_msg = ''
        with mock.patch.object(tablet.sensors, 'build', fake_sensor_v100), \
                mock.patch.object(tablet.stock_firmware, 'stock', fake_stock_v100), \
                mock.patch('os.fsync'):
            try:
                tablet.TabletInstaller(
                    'install', layout='android-macos', region='zh_CN', shell=shell, fastboot=fb,
                    work=vt.root / 'work-unmerged', assembly=assembly_dict,
                ).run()
            except ValueError as exc:
                got_unmerged_msg = str(exc)
        assert 'Earlier interrupted install erased userdata during an unmerged Android OTA' in got_unmerged_msg, got_unmerged_msg
        assert 'nothing written' not in got_unmerged_msg and len(got_unmerged_msg) <= 300
        assert vt.log == [], f'unmerged refusal wrote to disk: {vt.log}'

        # Subcase 2a: slot A in super IS whole -> stale misc Virtual-A/B marker is bypassed and install finishes!
        write_super_and_vbmeta(slot_a_whole=True)
        spec['action'] = 'run_installer'
        spec['mode'] = 'install'
        spec['layout'] = 'android-macos'

    if action == 'sim9_every_hyperos':
        # The packed installer's complete device check on every official HyperOS there is data for, and on one that does not exist yet.
        import hyperos_builds
        builds = hyperos_builds.official()
        later = 'a later HyperOS'
        builds[later] = hyperos_builds.future(builds)
        parts_dir, refused_builds = vt.root / 'dev/disk/by-partlabel', []
        for number, (build, images) in enumerate(builds.items()):
            for verification in (True, False):
                hyperos_builds.write(parts_dir, build, images, vt.boot('vendor_boot_a'), verification, absent=('later_ext',))
                try:
                    with mock.patch.object(slots, 'LocalFastboot', VirtualFastboot):
                        vt.slots = slots.report(shell)
                    app_check = tablet.TabletInstaller('install', 'android-macos', 'zh_CN', shell, fb,
                                                       work=vt.root / f'work-build-{number}-{int(verification)}', assembly=assembly_dict)
                    app_check.connect()
                    app_check.check_slot(True, False, esp={})
                    tablet.plan(app_check.table, 'android-macos', {})
                except (ValueError, RuntimeError, SystemExit) as exc:
                    refused_builds.append(f'{build} (verification {"on" if verification else "off"}): {str(exc)[:160]}')
        assert not refused_builds, 'a healthy tablet is refused: ' + '; '.join(refused_builds)
        assert vt.log == [], f'the device check wrote to disk: {vt.log}'

        # The later one's firmware: other contents than every known set, and nothing but the GPU's files where they were.
        gpu = [r for r in stock_firmware.sets()[-1]['files'] if r['name'].startswith('gen80000_') and r.get('path')]
        gpu_files = {r['path']: (b'\x7fELF' if r['name'].endswith('.mbn') else b'') + b'later firmware ' * 9 for r in gpu}

        @contextmanager
        def later_stock(_sh):
            yield types.SimpleNamespace(read=lambda r: gpu_files.get(r['path']))
        with mock.patch.object(assembly.stock_firmware, 'stock', later_stock):
            assembly.check_firmware(shell)
        spec['action'] = 'run_installer'   # and the whole installation on it

    if action == 'prepare_custom_4os':
        # Split windows_data -> windows_msr + windows_c + windows_winre, populate EFI/Microsoft & OS markers
        import layout as layout_mod
        old = tablet.parse(disks.report(vt.disk))
        win = old.part('windows_data')
        msr_blocks = (16 << 20) // PAGE
        winre_blocks = (496 << 20) // PAGE
        c_blocks = (win.last - win.first + 1) - msr_blocks - winre_blocks
        split_parts = []
        for p in old.parts:
            if p.name != 'windows_data':
                split_parts.append(p)
                continue
            msr = layout_mod.made(old, 0, win.first, msr_blocks, layout_mod.WINDOWS_MSR_NAME)
            c_part = layout_mod.made(old, 0, msr.last + 1, c_blocks, layout_mod.WINDOWS_C_NAME)
            winre = layout_mod.made(old, 0, c_part.last + 1, winre_blocks, layout_mod.WINDOWS_WINRE_NAME)
            split_parts.extend([msr, c_part, winre])
        split = layout_mod.replace(old, parts=[layout_mod.replace(p, number=i) for i, p in enumerate(split_parts, 1)])
        disks.Gpt(vt.disk).sgdisk(*tablet.commands(old, split)[1:-1])
        vt.table = None
        vt.sysfs()
        vt.data('userdata').write_bytes(b'android-photos')
        vt.data('windows_msr').write_bytes(b'msr-16m')
        vt.data('windows_c').write_bytes(b'windows-11-ntfs')
        vt.data('windows_winre').write_bytes(b'winre-image')
        vt.data('linux_rootfs').write_bytes(b'ubuntu-24.04-ext4')
        esp_dir = vt.data('esp')
        (esp_dir / 'EFI/Microsoft/Boot').mkdir(parents=True, exist_ok=True)
        (esp_dir / 'EFI/Microsoft/Boot/bootmgfw.efi').write_bytes(b'MS-BOOTMGFW-EFI')
        (esp_dir / 'EFI/UniXNU/Ubuntu').mkdir(parents=True, exist_ok=True)
        (esp_dir / 'EFI/UniXNU/Ubuntu/Image').write_bytes(b'UBUNTU-KERNEL')
        shared_dir = vt.data('shared_data')
        (shared_dir / 'owner-keep.txt').write_bytes(b'custom-shared-partition-payload')
        extra_entries = (
            '\n[[entry]]\nid = "windows"\ntitle = "Windows 11"\ntype = "efi"\n'
            'path = "/EFI/Microsoft/Boot/bootmgfw.efi"\n'
            '\n[[entry]]\nid = "ubuntu"\ntitle = "Ubuntu"\ntype = "linux"\n'
            'path = "Ubuntu/Image"\n'
        )
        menu_p = esp_dir / tablet.MENU
        menu_p.write_text(menu_p.read_text() + extra_entries)
        return dict(ok=True, parts=vt.parts)

    def fake_sensor_build(_text, stage, _reader):
        pack = stage / 'piano-sensors.pack'
        pack.write_bytes(b'sensors-pack')
        return pack

    @contextmanager
    def fake_tablet_stock(_sh):
        yield None

    # Optional BOE touch probe during Sim 1
    boe_touch_doc = None
    if spec.get('probe_boe_touch'):
        node = vt.root / 'sys/class/misc/nvt-thp-0'
        (node / 'device').mkdir(parents=True, exist_ok=True)
        (node / 'device/panel_vendor').write_text('boe\n')
        odm_dir = vt.root / 'stock_fs/odm_a'
        (odm_dir / 'etc/thp').mkdir(parents=True, exist_ok=True)
        (odm_dir / 'etc/thp/piano_nova_boe_thp_config.ini').write_bytes(_synthetic_thp_ini(26))

        @contextmanager
        def touch_stock(_sh):
            yield types.SimpleNamespace(root=lambda _p: odm_dir)

        with mock.patch.object(touch.stock_firmware, 'stock', touch_stock):
            touch.calibrate(shell, touch.controller(shell))
        boe_touch_doc = json.loads((vt.root / 'run/piano/thp-calibration.json').read_text())

    mode = spec['mode']
    layout_arg = spec.get('layout')
    sizes_arg = spec.get('sizes')
    target_rel = spec.get('target_release')

    with mock.patch.object(tablet.sensors, 'build', fake_sensor_build), \
            mock.patch.object(tablet.stock_firmware, 'stock', fake_tablet_stock), \
            mock.patch('os.fsync'):
        app = tablet.TabletInstaller(
            mode,
            layout=layout_arg,
            region='zh_CN',
            shell=shell,
            fastboot=fb,
            work=vt.root / f'work-{mode}',
            assembly=assembly_dict,
            target_release=target_rel,
            sizes=sizes_arg,
        )
        app.run()

        second_fetch_bytes = None
        if spec.get('verify_zero_redownload'):
            app.env_bytes = 0
            app.fetch_env(app.table)
            second_fetch_bytes = app.env_bytes

    esp_files = vt.files('esp')
    menu_text = esp_files.get(tablet.MENU, b'').decode('utf-8', 'replace')
    parsed_menu = menu_config.parse(menu_text) if menu_text else {}
    macos_folder = menu_config.macos_folder(menu_text) if 'macos' in parsed_menu else None
    version_doc = json.loads(esp_files[f'{macos_folder}/VERSION'].decode()) if macos_folder and f'{macos_folder}/VERSION' in esp_files else None
    backup_doc = json.loads(esp_files[f'{tablet.BACKUP}/backup.json'].decode()) if f'{tablet.BACKUP}/backup.json' in esp_files else None
    maint_dir = environment.installer_directory(menu_text) if menu_text else None
    hooked_payload = None
    try:
        hooked_payload = hook_mod['inspect_hooked_boot'](vt.boot('boot_a')) is not None
    except ValueError:
        hooked_payload = False

    return dict(
        ok=True,
        env_bytes=app.env_bytes,
        second_fetch_bytes=second_fetch_bytes,
        parts=vt.parts,
        log=vt.log,
        self_image_calls=vt.self_image_calls,
        macos_folder=macos_folder,
        macos_version=version_doc,
        maint_dir=maint_dir,
        menu_text=menu_text,
        backup=backup_doc,
        hooked_boot_a=hooked_payload,
        esp_paths=sorted(esp_files.keys()),
        shared_paths=sorted(vt.files('shared_data').keys()) if 'shared_data' in vt.parts else [],
        boe_touch=boe_touch_doc,
    )


# --- Orchestrating the 6 End-to-End Simulations in Part B ---

def _synthesize_prev_dist(cur_rel, out_dir):
    """Synthesize a v0.9.0 baseline release from DIST_DIR when --prev-dist is omitted."""
    out = Path(out_dir)
    shutil.copytree(cur_rel.dist, out)
    prev_ver = '0.9.0'
    manifest = json.loads((out / prebuilt.MANIFEST_NAME).read_text())
    manifest['version'] = prev_ver
    (out / prebuilt.MANIFEST_NAME).write_text(json.dumps(manifest, indent=2, sort_keys=True) + '\n')
    (out / prebuilt.INSTALLER_NAME).unlink()
    sums_path = prebuilt.write_sums(out)

    root = Path(tempfile.mkdtemp(dir=out.parent, prefix='prev-root-'))
    try:
        for rel_p, body in cur_rel.files.items():
            if rel_p == 'init' or any(rel_p.startswith(p) for p in RUNTIME_EXTRACT_PREFIXES[1:]):
                dst = root / rel_p
                dst.parent.mkdir(parents=True, exist_ok=True)
                dst.write_bytes(body)
                dst.chmod(cur_rel.modes.get(rel_p, 0o644) & 0o777 or 0o644)
        (root / 'opt/piano/src/VERSION').write_text(prev_ver + '\n')
        (root / 'opt/piano/prebuilt.sha256').write_bytes(sums_path.read_bytes())
        rdoc = json.loads((root / 'opt/piano/release.json').read_text())
        rdoc['version'] = prev_ver
        rdoc['assets'] = re.sub(r'/v[^/]+$', f'/v{prev_ver}', rdoc['assets'])
        (root / 'opt/piano/release.json').write_text(json.dumps(rdoc) + '\n')
        idoc = json.loads((root / 'etc/piano-installer.json').read_text())
        idoc['version'] = prev_ver
        idoc['url'] = re.sub(r'/v[^/]+/installer\.img$', f'/v{prev_ver}/installer.img', idoc['url'])
        (root / 'etc/piano-installer.json').write_text(json.dumps(idoc, indent=2) + '\n')

        build_env = runpy.run_path(str(REPO / 'tooling/installer/build-environment'))
        boot_hook = runpy.run_path(str(REPO / 'tooling/installer/boot-hook.py'))
        cpio_p = out.parent / 'prev.cpio'
        build_env['newc'](root, cpio_p)
        ramdisk = lzma.compress(cpio_p.read_bytes(), format=lzma.FORMAT_XZ, check=lzma.CHECK_CRC32, preset=0)
        cpio_p.unlink()
        initrd_sha = sha256_bytes(ramdisk)
        cmdline = (
            'rdinit=/init piano.installer=1 console=tty0 fbcon=map:1 vt.global_cursor_default=0 panic=10 log_buf_len=2M '
            f'cpuidle.off=1 deferred_probe_timeout=-1 piano.initrd_sha256={initrd_sha}'
        ).encode()
        payload = boot_hook['write_v2_boot'](
            cur_rel.boot['kernel_gz'], ramdisk, cur_rel.boot['dtb'], cmdline, 0, build_env['ADDRESSES']
        )
        (out / prebuilt.INSTALLER_NAME).write_bytes(payload)
        prebuilt.write_sums(out)
    finally:
        shutil.rmtree(root, ignore_errors=True)
    return out


_SIM8_LAUNCHCTL_STUB = r'''#!/bin/sh
L=$LAUNCHD
mkdir -p "$L"
touch "$L/loaded" "$L/disabled" "$L/enabled"
case "$1" in
  print)
    case "$2" in
      system|gui/*|user/*)
        case "$2" in
          */*/*) ;;
          system|gui/*|user/*)
            if ! grep -Eq "^${2}/" "$L/loaded" && [ "$2" != "system" ]; then exit 113; fi ;;
        esac ;;
    esac
    case "$2" in
      system/*|gui/*/*|user/*/*)
        grep -qxF "$2" "$L/loaded" || exit 113 ;;
    esac
    echo "$2 = {"
    service=$2; label=${service##*/}
    case "$label" in
      com.unixnu.piano*)
        case "$service" in
          system/*) printf '\tpath = /System/Cryptexes/App/System/Library/LaunchDaemons/%s.plist\n' "$label" ;;
          gui/*) printf '\tpath = /System/Cryptexes/App/System/Library/LaunchAgents/%s.plist\n' "$label" ;;
        esac ;;
    esac
    echo '}' ;;
  print-disabled|disable|enable)
    case "$2" in gui/0|gui/0/*) exit 125 ;; gui/*) t=user/${2#gui/} ;; *) t=$2 ;; esac
    if [ "$1" = print-disabled ]; then
      echo 'disabled services = {'
      while read -r x; do case $x in "$t"/*) printf '\t"%s" => disabled\n' "${x#"$t"/}" ;; esac; done < "$L/disabled"
      while read -r x; do case $x in "$t"/*) printf '\t"%s" => enabled\n' "${x#"$t"/}" ;; esac; done < "$L/enabled"
      echo '}'
      exit 0
    fi
    for f in disabled enabled; do grep -vxF "$t" "$L/$f" > "$L/$f.new" || :; mv "$L/$f.new" "$L/$f"; done
    if [ "$1" = disable ]; then echo "$t" >> "$L/disabled"; else echo "$t" >> "$L/enabled"; fi ;;
  bootstrap)
    label=$(basename "$3" .plist)
    grep -qxF "$2/$label" "$L/disabled" && exit 119
    grep -qxF "$2/$label" "$L/loaded" && exit 5
    echo "$2/$label" >> "$L/loaded" ;;
  bootout)
    grep -vxF "$2" "$L/loaded" > "$L/loaded.new" || :
    mv "$L/loaded.new" "$L/loaded" ;;
  kickstart|kill|asuser) exit 0 ;;
  *) exit 0 ;;
esac
'''


def _compile_host_esp_fat(dest_path):
    dest_path = Path(dest_path)
    dest_path.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run([
        'xcrun', 'clang', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
        str(REPO / 'tooling/native/piano-esp-fat/piano-esp-fat.c'),
        '-o', str(dest_path),
    ], check=True)
    dest_path.chmod(0o755)
    return dest_path


def _make_4k_raw_esp_image(img_path, size_mib=640):
    img_path = Path(img_path)
    total_bytes = size_mib * 1024 * 1024
    with img_path.open('wb') as fh:
        fh.truncate(total_bytes)
    mformat = shutil.which('mformat') or '/opt/homebrew/bin/mformat'
    if not Path(mformat).is_file():
        raise RuntimeError('mformat is required for 4K raw FAT32 ESP simulation (brew install mtools)')
    subprocess.run([
        mformat, '-i', str(img_path), '-F', '-S', '5', '-M', '4096',
        '-T', str(total_bytes // 4096), '-c', '1', '-v', 'PIANOESP', '::',
    ], check=True, capture_output=True, text=True)
    return img_path


def _check_fsck_msdos(img_path):
    res = subprocess.run(['/sbin/fsck_msdos', '-n', str(img_path)], capture_output=True, text=True)
    return res.returncode == 0, (res.stdout + '\n' + res.stderr).strip()


def _sync_dir_to_raw_esp(fat_bin, img_path, esp_dir):
    esp_dir = Path(esp_dir)
    with tempfile.TemporaryDirectory(prefix='raw-esp-snap-') as snap_s:
        snap = Path(snap_s)
        for top_rel in ('EFI', 'piano-update'):
            subprocess.run(
                [str(fat_bin), 'extract', '--if-exists', str(img_path), top_rel, str(snap / top_rel)],
                check=True, capture_output=True, text=True,
            )
        before_files = {
            p.relative_to(snap).as_posix(): p.read_bytes()
            for p in sorted(snap.rglob('*')) if p.is_file()
        }
        before_dirs = {
            p.relative_to(snap).as_posix()
            for p in sorted(snap.rglob('*')) if p.is_dir()
        }
    after_files = {
        p.relative_to(esp_dir).as_posix(): p
        for p in sorted(esp_dir.rglob('*'))
        if p.is_file()
    }
    after_dirs = {
        p.relative_to(esp_dir).as_posix()
        for p in sorted(esp_dir.rglob('*'))
        if p.is_dir()
    }
    removed_dirs = []
    for d in sorted(before_dirs - after_dirs):
        if not any(d.startswith(parent + '/') for parent in removed_dirs):
            removed_dirs.append(d)
    removed_files = [
        rel for rel in sorted(set(before_files) - set(after_files))
        if not any(rel.startswith(d + '/') for d in removed_dirs)
    ]
    for rel in (*removed_dirs, *removed_files):
        subprocess.run([str(fat_bin), 'rm', '--recursive', str(img_path), rel], check=True, capture_output=True, text=True)
    ordered_puts = [rel for rel in sorted(after_files) if rel != 'EFI/UniXNU/unixnu.toml']
    if 'EFI/UniXNU/unixnu.toml' in after_files:
        ordered_puts.append('EFI/UniXNU/unixnu.toml')
    for rel in ordered_puts:
        src = after_files[rel]
        if before_files.get(rel) != src.read_bytes():
            subprocess.run([str(fat_bin), 'put', str(img_path), str(src), rel], check=True, capture_output=True, text=True)


def _extract_raw_esp_to_dir(fat_bin, img_path, esp_dir):
    esp_dir = Path(esp_dir)
    for child in list(esp_dir.iterdir()):
        if child.is_dir() and not child.is_symlink():
            shutil.rmtree(child)
        else:
            child.unlink()
    esp_dir.with_name(esp_dir.name + '.kind').write_text('vfat')
    for top_rel in ('EFI', 'piano-update'):
        subprocess.run(
            [str(fat_bin), 'extract', '--if-exists', str(img_path), top_rel, str(esp_dir / top_rel)],
            check=True, capture_output=True, text=True,
        )


def _build_preupgrade_v121_userland(rel, out_dir):
    """Return (tar_path, apply_path, source_kind) for Sim8's pre-upgrade v1.2.1 userland."""
    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    setup_members = rel.archives.get('setup', {})
    target_pkg_bytes = setup_members.get(f'setup/{userland_seed.PACKAGE}', b'')
    with tempfile.NamedTemporaryFile(dir=out_dir, suffix='.tar') as tf:
        tf.write(target_pkg_bytes)
        tf.flush()
        target_files = userland_seed.read(Path(tf.name))
    target_dests = {row[8] for row in userland_seed.rows(target_files) if len(row) >= 9 and row[2] == '1'}
    is_full_desktop = '/Applications/PianoMonitor.app/Contents/MacOS/PianoMonitor' in target_dests

    sync_dir = Path(os.environ.get('PIANO_V121_SYNC_DIR', '/tmp/v121-sync'))
    real_tar = sync_dir / 'userland-update.tar'
    real_apply = sync_dir / 'apply-update.sh'
    if is_full_desktop and _version_tuple(rel.manifest.get('version')) >= (1, 3, 0) and real_tar.is_file() and real_apply.is_file():
        return real_tar, real_apply, 'real-v1.2.1-package'

    # Synthesize a genuine 1.2.1 pre-upgrade userland package from target_files:
    # - PianoMonitor.app/Contents/Resources/VERSION line 1 set to '1.2.1'
    # - v1.3.0-only units (piano-unlock, piano-sleepd) omitted so Sim8 proves v1.3.0 installs them cleanly
    # - piano-update.sh & stage_system.py present if absent in minimal synthetic fixtures
    v130_only_units = frozenset(('piano-unlock', 'piano-sleepd'))
    tree = {k: v for k, v in target_files.items() if k not in ('manifest.tsv', 'SHA256SUMS')}
    kept_rows = []
    saw_monitor_ver = False
    saw_piano_update = False
    saw_stage_system = False
    dropped_staged = set()

    for line in target_files['manifest.tsv'][0].decode('utf-8').splitlines():
        if not line or line.startswith('#'):
            kept_rows.append(line)
            continue
        cols = line.split('\t')
        if len(cols) < 10:
            continue
        unit, _kind, _on, _mode, _owner, _group, _sha, staged, dest, _label = cols[:10]
        if unit in v130_only_units:
            dropped_staged.add(staged)
            continue
        if dest == '/Applications/PianoMonitor.app/Contents/Resources/VERSION':
            saw_monitor_ver = True
            v121_bytes = b'1.2.1\n'
            tree[staged] = (v121_bytes, 0o644)
            cols[6] = sha256_bytes(v121_bytes)
            # Strip PianoMonitor's _CodeSignature check in synthetic fallback when VERSION bytes were rewritten
        elif dest == '/usr/local/bin/piano-update':
            saw_piano_update = True
        elif dest == '/usr/local/libexec/piano-update/stage_system.py':
            saw_stage_system = True
        kept_rows.append('\t'.join(cols))

    still_referenced = {
        ln.split('\t')[7] for ln in kept_rows if ln and not ln.startswith('#') and len(ln.split('\t')) >= 10
    }
    for st in dropped_staged - still_referenced:
        tree.pop(st, None)

    if not saw_monitor_ver:
        v121_bytes = b'1.2.1\n'
        st = 'files/piano-monitor-app/Resources/VERSION'
        tree[st] = (v121_bytes, 0o644)
        kept_rows.append(
            f'piano-monitor-app\tfile\t1\t0644\troot\twheel\t{sha256_bytes(v121_bytes)}\t{st}\t'
            '/Applications/PianoMonitor.app/Contents/Resources/VERSION\t-'
        )
    if not saw_piano_update:
        pu_bytes = (REPO / 'tooling/update/piano-update.sh').read_bytes()
        st = 'files/piano-update/piano-update'
        tree[st] = (pu_bytes, 0o755)
        kept_rows.append(
            f'piano-update\tfile\t1\t0755\troot\twheel\t{sha256_bytes(pu_bytes)}\t{st}\t/usr/local/bin/piano-update\t-'
        )
    if not saw_stage_system:
        ss_bytes = (REPO / 'tooling/update/stage_system.py').read_bytes()
        st = 'files/piano-update/stage_system.py'
        tree[st] = (ss_bytes, 0o644)
        kept_rows.append(
            f'piano-update\tfile\t1\t0644\troot\twheel\t{sha256_bytes(ss_bytes)}\t{st}\t'
            '/usr/local/libexec/piano-update/stage_system.py\t-'
        )

    tree['manifest.tsv'] = (('\n'.join(kept_rows) + '\n').encode('utf-8'), 0o644)
    sums_text = ''.join(f'{sha256_bytes(data)}  {name}\n' for name, (data, _) in sorted(tree.items()))
    tree['SHA256SUMS'] = (sums_text.encode('utf-8'), 0o644)

    stage_mod = runpy.run_path(str(REPO / 'tooling/userland/stage.py'))
    archive_bytes = stage_mod['deterministic_tar'](tree, 'userland')
    archive_sha = sha256_bytes(archive_bytes)
    apply_text = stage_mod['APPLY'].format(staging=shlex.quote('/private/var/piano/userland'), tar_sha=archive_sha)

    tar_out = out_dir / 'v121-pre-userland-update.tar'
    apply_out = out_dir / 'v121-pre-apply-update.sh'
    tar_out.write_bytes(archive_bytes)
    apply_out.write_text(apply_text, encoding='utf-8')
    apply_out.chmod(0o755)
    return tar_out, apply_out, 'synthesized-v1.2.1-package'


def _boot_runtime_from_esp(esp_store, temp_root):
    """Reboot virtual tablet from ESP unixnu.toml's maint-linux entry (decompressing resident initramfs.img)."""
    menu_text = (Path(esp_store) / 'EFI/UniXNU/unixnu.toml').read_text()
    doc = tomllib.loads(menu_text)
    entry = next((e for e in doc.get('entry', ()) if e.get('id') == 'maint-linux'), None)
    if not entry:
        raise ValueError('ESP unixnu.toml has no maint-linux entry')
    initrd_rel = entry['initrd'].lstrip('/')
    if not initrd_rel.startswith('EFI/UniXNU/'):
        initrd_rel = 'EFI/UniXNU/' + initrd_rel
    ramdisk_bytes = (Path(esp_store) / initrd_rel).read_bytes()
    files, modes, _ = parse_cpio_newc(lzma.decompress(ramdisk_bytes))
    boot_root = Path(tempfile.mkdtemp(dir=temp_root, prefix='esp-boot-'))
    for rel_p, body in files.items():
        if rel_p == 'init' or any(rel_p.startswith(p) for p in RUNTIME_EXTRACT_PREFIXES[1:]):
            if rel_p.startswith('etc/ssl/'):
                continue
            dst = boot_root / rel_p
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_bytes(body)
            dst.chmod(modes.get(rel_p, 0o644) & 0o777 or 0o644)
    return boot_root, entry['args']


def run_part_b(rel, prev_rel=None, strict_zero_proxy=False):
    """Run all 6 end-to-end virtual tablet flashing/upgrade/network scenarios executing unpacked installer.img code."""
    runtime = rel.materialize_runtime()
    cur_ver = rel.manifest.get('version', '0.0.0')
    cur_cmdline = rel.boot['cmdline'] + ' androidboot.serialno=virtualpad01'
    cur_sha8 = _cmdline_kv(rel.boot['cmdline']).get('piano.initrd_sha256', '')[:8]

    if prev_rel is None:
        synth_dir = rel.temp_root / 'synth-prev-dist'
        _synthesize_prev_dist(rel, synth_dir)
        prev_rel = UnpackedRelease(synth_dir, rel.temp_root, load_archives=False)
    prev_runtime = prev_rel.materialize_runtime()
    prev_ver = prev_rel.manifest.get('version', '0.9.0')
    prev_cmdline = prev_rel.boot['cmdline'] + ' androidboot.serialno=virtualpad01'

    uefi_test_blob = 'VIRTUAL-UEFI-DXE-MODULE-PAYLOAD'
    uefi_url = 'https://raw.githubusercontent.com/lenzhang/piano-uefi-test/main/DxeDriver.efi'
    releases_map = {cur_ver: rel.dist, prev_ver: prev_rel.dist}
    # Also map whatever version /etc/piano-installer.json claims so mutated images reach the mock server
    try:
        claimed_ver = json.loads(rel.files.get('etc/piano-installer.json', b'{}').decode()).get('version')
        if claimed_ver and claimed_ver not in releases_map:
            releases_map[claimed_ver] = rel.dist
    except ValueError:
        pass

    from concurrent.futures import ThreadPoolExecutor

    def make_net():
        return MockReleaseNetwork(releases_map, uefi_blobs={uefi_url: uefi_test_blob.encode()})

    def sim1():
        t0 = time.monotonic()
        problems = []
        t1_root = rel.temp_root / 'sim1-tablet'
        t1_root.mkdir(parents=True)
        with make_net() as net:
            r1 = _run_sim_subprocess(runtime, dict(
                runtime_root=str(runtime),
                tablet_root=str(t1_root),
                mock_port=net.port,
                cmdline=cur_cmdline,
                action='run_installer',
                mode='install',
                layout='android-macos',
                disk_kind='256gb_64entry',
                probe_boe_touch=True,
                verify_zero_redownload=True,
            ))
            reqs = net.snapshot_requests()
        if not r1.get('ok'):
            problems.append(f'install failed: {r1.get("error")}')
        else:
            if not r1.get('hooked_boot_a'):
                problems.append('boot_a was not hooked with selector + UEFI')
            if (r1.get('backup') or {}).get('android_source') != 'current':
                problems.append(f'expected android_source="current" backup, got {r1.get("backup")}')
            if 'EFI/UniXNU/Installer/backup/android/boot_a.img' not in r1.get('esp_paths', ()):
                problems.append('ESP missing original boot_a.img backup')
            want_maint = f'EFI/UniXNU/Installer/{cur_ver}-{cur_sha8}'
            if r1.get('maint_dir') != want_maint:
                problems.append(f'ESP maint-linux dir {r1.get("maint_dir")!r} != {want_maint!r}')
            if r1.get('second_fetch_bytes') != 0:
                problems.append(f'piano-self-image did not report present: re-downloaded {r1.get("second_fetch_bytes")} B')
            img_starts = [
                q for q in reqs
                if q['path'].endswith('/installer.img') and (not q.get('range') or q['range'].startswith('bytes=0-'))
            ]
            if len(img_starts) != 1:
                problems.append(f'expected exactly 1 initial installer.img fetch and 0 re-downloads, saw {len(img_starts)}')
            boe = r1.get('boe_touch') or {}
            if boe.get('project_vendor_id') != 26 or boe.get('invert_y') is not True:
                problems.append(f'BOE touch calibration invalid: {boe}')
        return dict(
            id='Sim1',
            title='Fresh install on HyperOS 3 (slot _a, BOE panel, 64-entry factory GPT)',
            ok=not problems,
            problems=problems,
            elapsed_s=round(time.monotonic() - t0, 3),
        )

    def sim2():
        t0 = time.monotonic()
        problems = []
        t2_root = rel.temp_root / 'sim2-tablet'
        t2_root.mkdir(parents=True)
        with make_net() as net:
            r2 = _run_sim_subprocess(runtime, dict(
                runtime_root=str(runtime),
                tablet_root=str(t2_root),
                mock_port=net.port,
                cmdline=cur_cmdline,
                action='sim2_slot_b_and_os4_fw',
                mode='install',
                layout='macos',
            ))
        if not r2.get('ok'):
            problems.append(f'Slot-B / HyperOS 4.0.5 simulation failed: {r2.get("error")}')
        elif (r2.get('macos_version') or {}).get('version') != cur_ver:
            problems.append(f'standalone macOS version {(r2.get("macos_version") or {}).get("version")!r} != {cur_ver!r}')
        return dict(
            id='Sim2',
            title='HyperOS 4.0.5 post-OTA (Slot-B dual-boot guard & cross-set vpu35_4v.mbn repin)',
            ok=not problems,
            problems=problems,
            elapsed_s=round(time.monotonic() - t0, 3),
        )

    def sim3():
        t0 = time.monotonic()
        problems = []
        with make_net() as net:
            t3a_root = rel.temp_root / 'sim3a-tablet'
            t3a_root.mkdir(parents=True)
            r3a = _run_sim_subprocess(runtime, dict(
                runtime_root=str(runtime),
                tablet_root=str(t3a_root),
                mock_port=net.port,
                cmdline=cur_cmdline,
                action='run_installer',
                mode='install',
                layout='android-macos',
                corrupt_boot_a='magisk',
            ))
            if not r3a.get('ok'):
                problems.append(f'boot_b partner auto-recovery failed: {r3a.get("error")}')
            elif (r3a.get('backup') or {}).get('android_source') != 'slot_b' or not r3a.get('hooked_boot_a'):
                problems.append(f'expected slot_b recovery + hooked boot_a, got backup={r3a.get("backup")}')

            t3b_root = rel.temp_root / 'sim3b-tablet'
            t3b_root.mkdir(parents=True)
            r3b = _run_sim_subprocess(runtime, dict(
                runtime_root=str(runtime),
                tablet_root=str(t3b_root),
                mock_port=net.port,
                cmdline=cur_cmdline,
                action='run_installer',
                mode='install',
                layout='android-macos',
                corrupt_boot_a='magisk',
                remove_boot_b=True,
            ))
            if not r3b.get('ok'):
                problems.append(f'permissive rooted boot_a recovery failed: {r3b.get("error")}')
            elif not r3b.get('hooked_boot_a'):
                problems.append('permissive rooted boot_a was not hooked')
        return dict(
            id='Sim3',
            title='Modified/rooted boot_a auto-recovery (boot_b partner & Tier-5a permissive hook)',
            ok=not problems,
            problems=problems,
            elapsed_s=round(time.monotonic() - t0, 3),
        )

    def sim4():
        t0 = time.monotonic()
        problems = []
        t4_root = rel.temp_root / 'sim4-tablet'
        t4_root.mkdir(parents=True)
        with make_net() as net:
            r4_seed = _run_sim_subprocess(prev_runtime, dict(
                runtime_root=str(prev_runtime),
                tablet_root=str(t4_root),
                mock_port=net.port,
                cmdline=prev_cmdline,
                action='run_installer',
                mode='install',
                layout='android-macos',
            ))
            if not r4_seed.get('ok'):
                problems.append(f'baseline {prev_ver} install failed: {r4_seed.get("error")}')
            else:
                base_url = f'https://github.com/lenzhang/UniXNU-xiaomipad8pro/releases/download/v{cur_ver}'
                r4_pass1 = _run_sim_subprocess(prev_runtime, dict(
                    runtime_root=str(prev_runtime),
                    tablet_root=str(t4_root),
                    mock_port=net.port,
                    cmdline=prev_cmdline,
                    action='run_installer',
                    mode='update-installer',
                    target_release=dict(
                        version=cur_ver,
                        tag=f'v{cur_ver}',
                        sums_url=f'{base_url}/{prebuilt.SUMS_NAME}',
                        image_url=f'{base_url}/{prebuilt.INSTALLER_NAME}',
                    ),
                ))
                want_maint = f'EFI/UniXNU/Installer/{cur_ver}-{cur_sha8}'
                if not r4_pass1.get('ok'):
                    problems.append(f'Pass 1 update_installer() failed: {r4_pass1.get("error")}')
                elif r4_pass1.get('maint_dir') != want_maint:
                    problems.append(f'Pass 1 unixnu.toml maint-linux={r4_pass1.get("maint_dir")!r} != {want_maint!r}')
                else:
                    esp_part_first = r4_pass1['parts']['esp']['first']
                    esp_store = t4_root / f'store/{esp_part_first}'
                    pass2_runtime, pass2_args = _boot_runtime_from_esp(esp_store, rel.temp_root)
                    net.clear_requests()
                    r4_pass2 = _run_sim_subprocess(pass2_runtime, dict(
                        runtime_root=str(pass2_runtime),
                        tablet_root=str(t4_root),
                        mock_port=net.port,
                        cmdline=pass2_args,
                        action='run_installer',
                        mode='update',
                    ))
                    pass2_img_reqs = [q for q in net.snapshot_requests() if q['path'].endswith('/installer.img')]
                    if not r4_pass2.get('ok'):
                        problems.append(f'Pass 2 update() failed: {r4_pass2.get("error")}')
                    else:
                        if r4_pass2.get('env_bytes') != 0 or pass2_img_reqs:
                            problems.append(
                                f'Pass 2 re-downloaded installer.img! env_bytes={r4_pass2.get("env_bytes")}, '
                                f'http_requests={len(pass2_img_reqs)}'
                            )
                        got_ver = (r4_pass2.get('macos_version') or {}).get('version')
                        if got_ver != cur_ver:
                            problems.append(f'Pass 2 ESP macos VERSION={got_ver!r} != {cur_ver!r}')
                        if r4_pass2.get('maint_dir') != want_maint:
                            problems.append(
                                f'Pass 2 downgraded/changed ESP maint-linux to {r4_pass2.get("maint_dir")!r} (expected {want_maint!r})'
                            )
        return dict(
            id='Sim4',
            title=f'Wireless 2-pass OTA upgrade ({prev_ver} -> {cur_ver}, 0 Pass-2 installer.img re-downloads)',
            ok=not problems,
            problems=problems,
            elapsed_s=round(time.monotonic() - t0, 3),
        )

    def sim5():
        t0 = time.monotonic()
        problems = []
        with make_net() as net:
            for label, disk_kind, layout_name, sizes, split_4os in (
                ('512GB-165GiB-Shared', '512gb', 'android-macos', {'shared': 165}, False),
                ('1TB-275GiB-Shared-4OS', '1tb', 'android-windows-linux-macos', {'shared': 275}, True),
            ):
                t5_root = rel.temp_root / f'sim5-{label}'
                t5_root.mkdir(parents=True)
                seed = _run_sim_subprocess(runtime, dict(
                    runtime_root=str(runtime),
                    tablet_root=str(t5_root),
                    mock_port=net.port,
                    cmdline=cur_cmdline,
                    action='run_installer',
                    mode='install',
                    layout=layout_name,
                    disk_kind=disk_kind,
                    sizes=sizes,
                ))
                if not seed.get('ok'):
                    problems.append(f'{label} initial layout failed: {seed.get("error")}')
                    continue
                before_parts = seed['parts']
                if split_4os:
                    prep = _run_sim_subprocess(runtime, dict(
                        runtime_root=str(runtime),
                        tablet_root=str(t5_root),
                        mock_port=net.port,
                        cmdline=cur_cmdline,
                        action='prepare_custom_4os',
                    ))
                    if not prep.get('ok'):
                        problems.append(f'{label} 4-OS prep failed: {prep.get("error")}')
                        continue
                    before_parts = prep['parts']
                else:
                    shared_store = t5_root / f'store/{before_parts["shared_data"]["first"]}'
                    (shared_store / 'owner-keep.txt').write_bytes(b'custom-shared-partition-payload')

                want_shared_gib = ((before_parts['shared_data']['last'] - before_parts['shared_data']['first'] + 1) * PAGE) >> 30
                if want_shared_gib != sizes['shared']:
                    problems.append(f'{label}: shared_data size {want_shared_gib} GiB != {sizes["shared"]} GiB')

                for tx_mode in ('reinstall-macos', 'update'):
                    tx = _run_sim_subprocess(runtime, dict(
                        runtime_root=str(runtime),
                        tablet_root=str(t5_root),
                        mock_port=net.port,
                        cmdline=cur_cmdline,
                        action='run_installer',
                        mode=tx_mode,
                    ))
                    if not tx.get('ok'):
                        problems.append(f'{label} {tx_mode} failed: {tx.get("error")}')
                        break
                    if tx['parts'] != before_parts:
                        problems.append(f'{label} {tx_mode} mutated GPT entries or macos_data.first LBA')
                    shared_keep = t5_root / f'store/{tx["parts"]["shared_data"]["first"]}/owner-keep.txt'
                    if not shared_keep.is_file() or shared_keep.read_bytes() != b'custom-shared-partition-payload':
                        problems.append(f'{label} {tx_mode} lost user file on custom shared_data')
                    if split_4os:
                        if 'EFI/Microsoft/Boot/bootmgfw.efi' not in tx['esp_paths']:
                            problems.append(f'{label} {tx_mode} wiped EFI/Microsoft/Boot/bootmgfw.efi')
                        if 'id = "windows"' not in tx['menu_text'] or 'id = "ubuntu"' not in tx['menu_text']:
                            problems.append(f'{label} {tx_mode} lost Windows/Ubuntu entries in unixnu.toml')
                        for wpart, marker in (
                            ('windows_msr', b'msr-16m'),
                            ('windows_c', b'windows-11-ntfs'),
                            ('windows_winre', b'winre-image'),
                            ('linux_rootfs', b'ubuntu-24.04-ext4'),
                        ):
                            pfile = t5_root / f'store/{tx["parts"][wpart]["first"]}'
                            if pfile.read_bytes() != marker:
                                problems.append(f'{label} {tx_mode} modified {wpart} contents')
        return dict(
            id='Sim5',
            title='Custom Shared (165 GiB / 275 GiB) & 4-OS Windows/Ubuntu GPT + LBA invariance',
            ok=not problems,
            problems=problems,
            elapsed_s=round(time.monotonic() - t0, 3),
        )

    def sim6():
        t0 = time.monotonic()
        problems = []
        gaps = []
        t6_root = rel.temp_root / 'sim6-tablet'
        t6_root.mkdir(parents=True)
        with make_net() as net:
            net.httpd.fault_china_zero_proxy = True
            r6 = _run_sim_subprocess(runtime, dict(
                runtime_root=str(runtime),
                tablet_root=str(t6_root),
                mock_port=net.port,
                cmdline=cur_cmdline,
                action='sim6_network',
                zero_proxy_fault=True,
                installer_sha256=sha256_file(rel.installer_path),
                uefi_test_blob=uefi_test_blob,
            ))
            reqs = net.snapshot_requests()
        if not r6.get('ok'):
            problems.append(f'zero-proxy mirror fallback failed on pinned assets: {r6.get("error")}')
        else:
            mirror_hits = [q for q in reqs if q['host'] == 'ghfast.top']
            if len(mirror_hits) < 5:
                problems.append(f'expected >= 5 ghfast.top mirror hits (3 archives + installer.img + UEFI), got {len(mirror_hits)}')
            gaps = list(r6.get('zero_proxy_gaps') or [])
            if strict_zero_proxy and gaps:
                problems.extend(gaps)
        return dict(
            id='Sim6',
            title='Mainland China zero-proxy network fault simulation (ghfast.top & Apple CDN)',
            ok=not problems,
            problems=problems,
            warnings=[] if strict_zero_proxy else gaps,
            elapsed_s=round(time.monotonic() - t0, 3),
        ), gaps

    def sim7():
        t0 = time.monotonic()
        problems = []
        t7_root = rel.temp_root / 'sim7-tablet'
        t7_root.mkdir(parents=True)
        with make_net() as net:
            r7 = _run_sim_subprocess(runtime, dict(
                runtime_root=str(runtime),
                tablet_root=str(t7_root),
                mock_port=net.port,
                cmdline=cur_cmdline,
                action='sim7_minor_ota_and_slot_recovery',
                mode='install',
                layout='android-macos',
            ))
        if not r7.get('ok'):
            problems.append(f'Minor-OTA firmware & interrupted-v1.0.0 slot recovery failed: {r7.get("error")}')
        else:
            if not r7.get('hooked_boot_a'):
                problems.append('Sim7 recovered install did not hook boot_a')
            if (r7.get('macos_version') or {}).get('version') != cur_ver:
                problems.append(f'Sim7 macOS version {(r7.get("macos_version") or {}).get("version")!r} != {cur_ver!r}')
            if 'shared_data' in (r7.get('parts') or {}):
                problems.append('Sim7 fresh install retained legacy shared_data partition')
            if 'macos_nvram' not in (r7.get('parts') or {}):
                problems.append('Sim7 fresh install missing macos_nvram partition')
        return dict(
            id='Sim7',
            title='Minor HyperOS 4 OTA (OS4.0.6+) firmware repin & interrupted v1.0.0 Virtual-A/B recovery',
            ok=not problems,
            problems=problems,
            elapsed_s=round(time.monotonic() - t0, 3),
        )

    def sim8():
        t0 = time.monotonic()
        problems = []
        t8_root = rel.temp_root / 'sim8-cross-version'
        t8_root.mkdir(parents=True)
        vt_root = t8_root / 'vt'
        vt_root.mkdir()
        mac_root = t8_root / 'macos-root'
        (mac_root / 'dev').mkdir(parents=True)
        (mac_root / 'dev/console').write_text('')
        for sub in ('private/var/piano', 'private/var/db/piano-userland', 'private/var/run', 'Library/Preferences'):
            (mac_root / sub).mkdir(parents=True, exist_ok=True)
        launchd_dir = t8_root / 'launchd'
        launchd_dir.mkdir()
        pad_state = t8_root / 'pad-state'
        pad_state.mkdir()
        (pad_state / 'bootargs').write_text('data-persist=2\n')
        (pad_state / 'flag').write_text('0\n')
        (pad_state / 'guard').write_text('82\n')

        bin_dir = t8_root / 'bin-no-msdosfs'
        bin_dir.mkdir()
        stubs = {
            'id': 'echo 0',
            'mount_msdos': 'echo "mount_msdos: disabled (26C91 has no msdosfs.kext)" >&2; exit 1',
            'diskutil': 'exit 1',
            'logger': 'exit 0',
            'sync': 'exit 0',
            'pmset': 'echo "Now drawing from \'AC Power\'"',
            'pgrep': 'exit 0',
            'shutdown': 'echo "$*" >> "$PAD_STATE/restarts"',
            'sysctl': '''case "$*" in
              "-n kern.bootargs") cat "$PAD_STATE/bootargs" ;;
              "-w machdep.piano_bootflag=11") echo 176 > "$PAD_STATE/flag" ;;
              "-n machdep.piano_bootflag") cat "$PAD_STATE/flag" ;;
              "-w machdep.piano_bootguard_clear=1") echo 0 > "$PAD_STATE/guard" ;;
              "-n kern.bootsessionuuid") echo "00000000-0000-0000-0000-000000000130" ;;
              *) exit 1 ;; esac''',
        }
        for sname, sbody in stubs.items():
            sp = bin_dir / sname
            sp.write_text('#!/bin/sh\n' + sbody + '\n')
            sp.chmod(0o755)
        lctl = bin_dir / 'launchctl'
        lctl.write_text(_SIM8_LAUNCHCTL_STUB)
        lctl.chmod(0o755)

        try:
            host_fat_bin = _compile_host_esp_fat(t8_root / 'host-bin/piano-esp-fat')
            v121_tar, v121_apply, v121_src = _build_preupgrade_v121_userland(rel, t8_root / 'v121-pkg')

            base_macos_env = {
                **{k: v for k, v in os.environ.items() if k not in ('http_proxy', 'https_proxy', 'HTTP_PROXY', 'HTTPS_PROXY')},
                'PATH': f'{bin_dir}:/usr/bin:/bin:/usr/sbin:/sbin:/opt/homebrew/bin',
                'PAD_STATE': str(pad_state),
                'LAUNCHD': str(launchd_dir),
                'PIANO_USERLAND_ROOT': str(mac_root),
                'PIANO_USERLAND_NOCHOWN': '1',
                'PIANO_HEALTHY_AFTER': '0',
                'PIANO_PYTHON3': sys.executable,
            }

            # 1) Apply v1.2.1 pre-upgrade userland into $R (NO /Volumes/Shared!) and install host piano-esp-fat at its target path.
            app_v121 = subprocess.run(
                ['/bin/sh', str(v121_apply), str(v121_tar)],
                env=base_macos_env, capture_output=True, text=True, timeout=120,
            )
            subprocess.run(
                ['/usr/bin/lockf', '-k', str(mac_root / 'private/var/db/piano-userland/install.lock'), '/usr/bin/true'],
                timeout=120, check=True,
            )
            if app_v121.returncode != 0:
                live_tail = ''
                live_log = mac_root / 'private/var/db/piano-userland/live.log'
                if live_log.is_file():
                    live_tail = live_log.read_text(errors='replace')[-400:]
                problems.append(f'v1.2.1 baseline userland apply failed ({v121_src}): {app_v121.stderr.strip()} {live_tail}')
                return dict(
                    id='Sim8',
                    title=f'Cross-version raw-FAT32 upgrade (1.2.1 -> {cur_ver}, no Shared, mount_msdos disabled)',
                    ok=False, problems=problems, elapsed_s=round(time.monotonic() - t0, 3),
                )

            target_esp_fat = mac_root / 'usr/local/libexec/piano-update/piano-esp-fat'
            target_esp_fat.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(host_fat_bin, target_esp_fat)
            target_esp_fat.chmod(0o755)

            mon_ver_file = mac_root / 'Applications/PianoMonitor.app/Contents/Resources/VERSION'
            pre_mon_ver = (mon_ver_file.read_text().splitlines() or [''])[0].strip() if mon_ver_file.is_file() else ''
            if pre_mon_ver != '1.2.1':
                problems.append(f'pre-upgrade PianoMonitor VERSION line 1 is {pre_mon_ver!r}, expected "1.2.1"')
            if (mac_root / 'Volumes/Shared').exists():
                problems.append('pre-upgrade root unexpectedly has /Volumes/Shared')

            # 2) Seed baseline GPT (with 0 shared_data partition!) and build a real 4K-sector raw FAT32 ESP image (PIANOESP).
            with make_net() as net:
                r8_seed = _run_sim_subprocess(prev_runtime, dict(
                    runtime_root=str(prev_runtime),
                    tablet_root=str(vt_root),
                    mock_port=net.port,
                    cmdline=prev_cmdline,
                    action='run_installer',
                    mode='install',
                    layout='android-macos',
                ))
                if not r8_seed.get('ok'):
                    problems.append(f'baseline virtual tablet seed failed: {r8_seed.get("error")}')
                    return dict(
                        id='Sim8',
                        title=f'Cross-version raw-FAT32 upgrade (1.2.1 -> {cur_ver}, no Shared, mount_msdos disabled)',
                        ok=False, problems=problems, elapsed_s=round(time.monotonic() - t0, 3),
                    )
                if 'shared_data' in (r8_seed.get('parts') or {}):
                    problems.append('Sim8 baseline GPT unexpectedly contains shared_data partition')

                esp_part_first = r8_seed['parts']['esp']['first']
                esp_store = vt_root / f'store/{esp_part_first}'
                esp_raw_img = _make_4k_raw_esp_image(t8_root / 'esp-4k-pianoesp.img', size_mib=640)
                _sync_dir_to_raw_esp(host_fat_bin, esp_raw_img, esp_store)

                # Pre-seed local UEFI recipe modules into EFI/UniXNU/Cache/uefi/<sha256> when available next to DIST_DIR
                # so old v1.2.1 stage_system.py --from DIST_DIR runs 100% offline.
                phb_mod = load_repo_module('pack_host_bundles_sim8', 'tooling/release/pack-host-bundles.py')
                _, remote_uefi = phb_mod.remote_uefi_recipe(rel.dist)
                uefi_search_roots = [
                    rel.dist.parent / 'kc-26C91/uefi-sources',
                    rel.dist.parent / 'factory/uefi-sources',
                ]
                for u_sha, (_u_url, u_size, u_src, u_rel) in sorted(remote_uefi.items()):
                    for u_root in uefi_search_roots:
                        cand = u_root / u_src / u_rel
                        if cand.is_file() and cand.stat().st_size == u_size and sha256_file(cand) == u_sha:
                            subprocess.run(
                                [str(host_fat_bin), 'put', str(esp_raw_img), str(cand), f'EFI/UniXNU/Cache/uefi/{u_sha}'],
                                check=True, capture_output=True, text=True,
                            )
                            break

                ok_fsck0, msg_fsck0 = _check_fsck_msdos(esp_raw_img)
                if not ok_fsck0:
                    problems.append(f'initial raw FAT32 ESP failed fsck_msdos -n: {msg_fsck0}')

                # 3) Run v1.2.1 piano-update stage-system --restart --from <rel.dist> --no-apple-kernel into raw FAT32 ESP
                #    with mount_msdos disabled and NO PIANO_ESP_FAT override (proving auto-discovery of $R/.../piano-esp-fat).
                v121_piano_update = mac_root / 'usr/local/bin/piano-update'
                stage_env = {**base_macos_env, 'PIANO_ESP_DEVICE': str(esp_raw_img)}
                st_res = subprocess.run(
                    ['/bin/sh', str(v121_piano_update), 'stage-system', '--restart', '--from', str(rel.dist), '--no-apple-kernel'],
                    env=stage_env, capture_output=True, text=True, timeout=180,
                )
                if st_res.returncode != 0:
                    problems.append(f'v1.2.1 piano-update stage-system failed on raw FAT32 ESP: {(st_res.stderr or st_res.stdout).strip()[-400:]}')
                else:
                    if (pad_state / 'flag').read_text().strip() != '176':
                        problems.append(f'v1.2.1 stage-system --restart did not set bootflag 176: {(pad_state / "flag").read_text()!r}')
                    for req_esp_rel in ('EFI/UniXNU/Cache/CACHE-READY', 'EFI/UniXNU/Installer/work/auto-update.json'):
                        if subprocess.run([str(host_fat_bin), 'exists', str(esp_raw_img), req_esp_rel]).returncode != 0:
                            problems.append(f'raw FAT32 ESP missing {req_esp_rel} after v1.2.1 stage-system')
                    ok_fsck1, msg_fsck1 = _check_fsck_msdos(esp_raw_img)
                    if not ok_fsck1:
                        problems.append(f'post-stage_system raw FAT32 ESP failed fsck_msdos -n: {msg_fsck1}')

                # 4) Boot the newly staged maint-linux initramfs directly from raw FAT32 ESP and run tablet.py update (no Shared!).
                if not problems:
                    _extract_raw_esp_to_dir(host_fat_bin, esp_raw_img, esp_store)
                    upd_runtime, upd_args = _boot_runtime_from_esp(esp_store, rel.temp_root)
                    r8_upd = _run_sim_subprocess(upd_runtime, dict(
                        runtime_root=str(upd_runtime),
                        tablet_root=str(vt_root),
                        mock_port=net.port,
                        cmdline=upd_args,
                        action='run_installer',
                        mode='update',
                    ))
                    if not r8_upd.get('ok'):
                        problems.append(f'Maintenance Linux {cur_ver} update failed: {r8_upd.get("error")}')
                    elif 'shared_data' in (r8_upd.get('parts') or {}):
                        problems.append('Maintenance Linux update unexpectedly created shared_data')
                    else:
                        _sync_dir_to_raw_esp(host_fat_bin, esp_raw_img, esp_store)
                        ok_fsck2, msg_fsck2 = _check_fsck_msdos(esp_raw_img)
                        if not ok_fsck2:
                            problems.append(f'post-tablet.py-update raw FAT32 ESP failed fsck_msdos -n: {msg_fsck2}')

                # 5) First-boot v1.2.1 piano-update reconciliation on raw FAT32 ESP (mount_msdos disabled, NO Shared!).
                if not problems:
                    menu_readback = t8_root / 'post-upd-unixnu.toml'
                    subprocess.run(
                        [str(host_fat_bin), 'get', str(esp_raw_img), 'EFI/UniXNU/unixnu.toml', str(menu_readback)],
                        check=True, capture_output=True, text=True,
                    )
                    menu_doc = tomllib.loads(menu_readback.read_text())
                    macos_entry = next((e for e in menu_doc.get('entry', ()) if e.get('id') == 'macos'), None)
                    if not macos_entry or not macos_entry.get('args'):
                        problems.append('upgraded unixnu.toml missing macos entry args')
                    else:
                        macos_args = macos_entry['args']
                        arg_kv = _cmdline_kv(macos_args)
                        full_ver = arg_kv.get('piano-version', '')
                        for req_upd in (
                            f'EFI/UniXNU/Update/{full_ver}/userland-update.tar',
                            f'EFI/UniXNU/Update/{full_ver}/apply-update.sh',
                            'EFI/UniXNU/Update/state.json',
                        ):
                            if subprocess.run([str(host_fat_bin), 'exists', str(esp_raw_img), req_upd]).returncode != 0:
                                problems.append(f'raw FAT32 ESP missing {req_upd} before first-boot reconciliation')

                        state_rb = t8_root / 'pre-boot-state.json'
                        subprocess.run(
                            [str(host_fat_bin), 'get', str(esp_raw_img), 'EFI/UniXNU/Update/state.json', str(state_rb)],
                            check=True, capture_output=True, text=True,
                        )
                        want_stage_sha = ((json.loads(state_rb.read_text()).get('default') or {}).get('stage')) or ''

                        (pad_state / 'bootargs').write_text(macos_args + '\n')
                        restarts_file = pad_state / 'restarts'
                        restarts_before = len(restarts_file.read_text().splitlines()) if restarts_file.is_file() else 0

                        boot1_env = {**stage_env, 'PIANO_ESP_FAT': str(host_fat_bin)}
                        boot1 = subprocess.run(
                            ['/bin/sh', str(v121_piano_update), 'boot'],
                            env=boot1_env, capture_output=True, text=True, timeout=180,
                        )
                        subprocess.run(
                            ['/usr/bin/lockf', '-k', str(mac_root / 'private/var/db/piano-userland/install.lock'), '/usr/bin/true'],
                            timeout=180, check=True,
                        )
                        if boot1.returncode != 0:
                            problems.append(f'first-boot v1.2.1 piano-update boot failed: {(boot1.stderr or boot1.stdout).strip()[-400:]}')

                        restarts_after = len(restarts_file.read_text().splitlines()) if restarts_file.is_file() else 0
                        if not problems and restarts_after > restarts_before:
                            # Reboot-only files (DirectMetal / PianoHelper) triggered one clean restart; run post-restart boot
                            # using host-arch PIANO_ESP_FAT while keeping the installed arm64e binary untouched at target_esp_fat.
                            boot2 = subprocess.run(
                                ['/bin/sh', str(mac_root / 'usr/local/bin/piano-update'), 'boot'],
                                env=boot1_env, capture_output=True, text=True, timeout=120,
                            )
                            if boot2.returncode != 0:
                                problems.append(f'post-restart piano-update boot failed: {(boot2.stderr or boot2.stdout).strip()[-400:]}')

                        # HARD-ASSERT 1: PianoMonitor.app/Contents/Resources/VERSION line 1 updated from 1.2.1 to cur_ver!
                        post_mon_ver = (mon_ver_file.read_text().splitlines() or [''])[0].strip() if mon_ver_file.is_file() else ''
                        if post_mon_ver != cur_ver:
                            live_tail = ''
                            live_log = mac_root / 'private/var/db/piano-userland/live.log'
                            if live_log.is_file():
                                live_tail = live_log.read_text(errors='replace')[-400:]
                            problems.append(
                                f'post-upgrade PianoMonitor VERSION line 1 is {post_mon_ver!r}, expected {cur_ver!r} ({live_tail})'
                            )

                        # HARD-ASSERT 2: Every active target binary/file in userland-update.tar (including piano-unlockd,
                        # piano-sleepd, piano-wallpaper-sync, piano-esp-fat) is installed at its target path in $R!
                        target_pkg_bytes = rel.archives.get('setup', {}).get(f'setup/{userland_seed.PACKAGE}', b'')
                        with tempfile.NamedTemporaryFile(dir=t8_root, suffix='.tar') as tf:
                            tf.write(target_pkg_bytes)
                            tf.flush()
                            t_files = userland_seed.read(Path(tf.name))
                        t_active = {
                            row[8]: row[6]
                            for row in userland_seed.rows(t_files)
                            if len(row) >= 9 and row[2] == '1' and row[1] == 'file'
                        }
                        must_verify = [
                            '/usr/local/libexec/piano-wallpaper-sync',
                            '/usr/local/libexec/piano-still-wallpaper',
                            '/usr/local/libexec/piano-update/piano-esp-fat',
                        ]
                        if _version_tuple(cur_ver) >= (1, 3, 0):
                            must_verify.extend([
                                '/usr/local/libexec/piano-unlockd',
                                '/usr/local/bin/piano-unlock-ctl',
                                '/Library/Security/SecurityAgentPlugins/PianoUnlock.bundle/Contents/MacOS/PianoUnlock',
                                '/usr/local/libexec/piano-sleepd',
                                '/private/var/ngpu/app-library/LaunchDaemons/com.unixnu.piano-sleepd.plist',
                            ])
                        for dest_rel in must_verify:
                            installed_p = mac_root / dest_rel.lstrip('/')
                            if not installed_p.is_file():
                                problems.append(f'post-upgrade root missing installed {dest_rel}')
                            elif dest_rel in t_active and sha256_file(installed_p) != t_active[dest_rel]:
                                problems.append(f'post-upgrade {dest_rel} SHA-256 mismatch against {cur_ver} manifest.tsv')

                        # HARD-ASSERT 3: EFI/UniXNU/Update/healthy written, EFI/UniXNU/Update/<full_ver> & Cache (but uefi/) deleted,
                        # zero /Volumes/Shared created, and /sbin/fsck_msdos -n passes with 0 errors!
                        healthy_rb = t8_root / 'readback-healthy'
                        if subprocess.run(
                            [str(host_fat_bin), 'get', str(esp_raw_img), 'EFI/UniXNU/Update/healthy', str(healthy_rb)],
                            capture_output=True, text=True,
                        ).returncode != 0:
                            problems.append('raw FAT32 ESP missing EFI/UniXNU/Update/healthy after boot reconciliation')
                        else:
                            got_healthy = healthy_rb.read_text().strip()
                            want_healthy = f'{full_ver} {want_stage_sha}'
                            if got_healthy != want_healthy:
                                problems.append(f'EFI/UniXNU/Update/healthy is {got_healthy!r}, expected {want_healthy!r}')
                        for gone_rel in (f'EFI/UniXNU/Update/{full_ver}', 'EFI/UniXNU/Cache/CACHE-READY', 'EFI/UniXNU/Cache/apple',
                                         'EFI/UniXNU/Cache/installer.img', 'EFI/UniXNU/Cache/piano-prebuilt-setup.tar.zst'):
                            if subprocess.run([str(host_fat_bin), 'exists', str(esp_raw_img), gone_rel]).returncode == 0:
                                problems.append(f'raw FAT32 ESP still contains stale {gone_rel} after boot reconciliation')
                        if (mac_root / 'Volumes/Shared').exists():
                            problems.append('upgrade created /Volumes/Shared despite no-Shared raw-FAT32 configuration')
                        ok_fsck3, msg_fsck3 = _check_fsck_msdos(esp_raw_img)
                        if not ok_fsck3:
                            problems.append(f'final raw FAT32 ESP failed fsck_msdos -n: {msg_fsck3}')
        except Exception as exc:  # noqa: BLE001
            problems.append(f'Sim8 unhandled exception: {type(exc).__name__}: {exc}')

        return dict(
            id='Sim8',
            title=f'Cross-version raw-FAT32 upgrade (1.2.1 -> {cur_ver}, no Shared, mount_msdos disabled)',
            ok=not problems,
            problems=problems,
            elapsed_s=round(time.monotonic() - t0, 3),
        )

    def sim9():
        t0 = time.monotonic()
        problems = []
        t9_root = rel.temp_root / 'sim9-tablet'
        t9_root.mkdir(parents=True)
        with make_net() as net:
            r9 = _run_sim_subprocess(runtime, dict(
                runtime_root=str(runtime),
                tablet_root=str(t9_root),
                mock_port=net.port,
                cmdline=cur_cmdline,
                action='sim9_every_hyperos',
                mode='install',
                layout='android-macos',
            ))
        if not r9.get('ok'):
            problems.append(f'Device check on every HyperOS build failed: {r9.get("error")}')
        else:
            if not r9.get('hooked_boot_a'):
                problems.append('Sim9 install on a later HyperOS did not hook boot_a')
            if (r9.get('macos_version') or {}).get('version') != cur_ver:
                problems.append(f'Sim9 macOS version {(r9.get("macos_version") or {}).get("version")!r} != {cur_ver!r}')
        return dict(
            id='Sim9',
            title='Every official HyperOS build and a later unknown one pass the device check and install',
            ok=not problems,
            problems=problems,
            elapsed_s=round(time.monotonic() - t0, 3),
        )

    def sim10():
        t0 = time.monotonic()
        problems = []
        t10_root = rel.temp_root / 'sim10-tablet'
        t10_root.mkdir(parents=True)
        with make_net() as net:
            r10 = _run_sim_subprocess(runtime, dict(
                runtime_root=str(runtime),
                tablet_root=str(t10_root),
                mock_port=net.port,
                cmdline=cur_cmdline,
                other_build=True,
                action='run_installer',
                mode='install',
                layout='android-macos',
                verify_zero_redownload=True,
            ))
        if not r10.get('ok'):
            problems.append(f'install from another build of {cur_ver} failed: {r10.get("error")}')
        else:
            if not r10.get('hooked_boot_a'):
                problems.append('Sim10 did not hook boot_a')
            want_maint = f'EFI/UniXNU/Installer/{cur_ver}-{cur_sha8}'
            if r10.get('maint_dir') != want_maint:
                problems.append(f'Sim10 ESP environment {r10.get("maint_dir")!r} is not the published {want_maint!r}')
            if r10.get('second_fetch_bytes') != 0:
                problems.append(f'Sim10 downloaded the environment again: {r10.get("second_fetch_bytes")} B')
        return dict(
            id='Sim10',
            title='The running installer is another build of its version than the published one',
            ok=not problems,
            problems=problems,
            elapsed_s=round(time.monotonic() - t0, 3),
        )

    with ThreadPoolExecutor(8) as pool:
        f10 = pool.submit(sim10)
        f1 = pool.submit(sim1)
        f2 = pool.submit(sim2)
        f3 = pool.submit(sim3)
        f4 = pool.submit(sim4)
        f5 = pool.submit(sim5)
        f6 = pool.submit(sim6)
        f7 = pool.submit(sim7)
        f8 = pool.submit(sim8)
        f9 = pool.submit(sim9)
        s6_res, zero_proxy_gaps = f6.result()
        results = [f1.result(), f2.result(), f3.result(), f4.result(), f5.result(), s6_res, f7.result(), f8.result(), f9.result(), f10.result()]

    return results, zero_proxy_gaps


def rehearse(dist_dir, prev_dist_dir=None, kc_path=None, strict_zero_proxy=False, bundles_dir=None):
    """Run Part A (7 gates / 12 pitfall checks) and Part B (10 virtual tablet simulations) and return report dict."""
    from concurrent.futures import ThreadPoolExecutor
    started = time.monotonic()
    with tempfile.TemporaryDirectory(prefix='piano-rehearse-') as tmp:
        temp_root = Path(tmp)
        if prev_dist_dir:
            with ThreadPoolExecutor(2) as pool:
                f_rel = pool.submit(UnpackedRelease, dist_dir, temp_root, True)
                f_prev = pool.submit(UnpackedRelease, prev_dist_dir, temp_root, False)
                rel, prev_rel = f_rel.result(), f_prev.result()
        else:
            rel = UnpackedRelease(dist_dir, temp_root, load_archives=True)
            prev_rel = None
        part_a, subcheck_count = run_part_a(rel, kc_path=kc_path, bundles_dir=bundles_dir)
        part_b, zero_proxy_gaps = run_part_b(rel, prev_rel=prev_rel, strict_zero_proxy=strict_zero_proxy)
    ok = all(g['ok'] for g in part_a) and all(s['ok'] for s in part_b)
    return dict(
        ok=ok,
        dist=str(Path(dist_dir).resolve()),
        prev_dist=str(Path(prev_dist_dir).resolve()) if prev_dist_dir else None,
        bundles=str(Path(bundles_dir).resolve()) if bundles_dir else None,
        kc=str(Path(kc_path).resolve()) if kc_path else None,
        version=rel.manifest.get('version'),
        part_a_subchecks=subcheck_count,
        part_a=part_a,
        part_b=part_b,
        zero_proxy_gaps=zero_proxy_gaps,
        elapsed_s=round(time.monotonic() - started, 3),
    )


def print_report(report):
    print(f'=== Release Preflight & Virtual Tablet Rehearsal (version {report["version"]}) ===')
    print(f'DIST: {report["dist"]}')
    if report['prev_dist']:
        print(f'PREV: {report["prev_dist"]}')
    if report.get('bundles'):
        print(f'BUNDLES: {report["bundles"]}')
    if report['kc']:
        print(f'KC:   {report["kc"]}')
    print(f'\n--- Part A: Scripted Historical Pitfall Audit ({report["part_a_subchecks"]} hard checks across 7 gates) ---')
    for g in report['part_a']:
        mark = 'PASS' if g['ok'] else 'FAIL'
        print(f'[{mark}] {g["id"]}: {g["title"]} ({len(g["subchecks"])} check(s), {g["elapsed_s"]:.2f}s)')
        for p in g['problems']:
            print(f'       - {p}')
    print(f'\n--- Part B: Virtual Tablet & Network End-to-End Rehearsal ({len(report["part_b"])} scenarios) ---')
    for s in report['part_b']:
        mark = 'PASS' if s['ok'] else 'FAIL'
        print(f'[{mark}] {s["id"]}: {s["title"]} ({s["elapsed_s"]:.2f}s)')
        for p in s['problems']:
            print(f'       - {p}')
        for w in s.get('warnings', ()):
            print(f'       ! [ZERO-PROXY GAP] {w}')
    passed_a = sum(1 for g in report['part_a'] if g['ok'])
    passed_b = sum(1 for s in report['part_b'] if s['ok'])
    verdict = 'PASS' if report['ok'] else 'FAIL'
    print(
        f'\nVERDICT: {verdict} — Part A {passed_a}/{len(report["part_a"])} gates '
        f'({report["part_a_subchecks"]} checks), Part B {passed_b}/{len(report["part_b"])} simulations '
        f'in {report["elapsed_s"]:.2f}s'
        + (f' ({len(report["zero_proxy_gaps"])} zero-proxy gap warning(s))' if report['zero_proxy_gaps'] else '')
    )


def _worker_cli(spec_path, out_path):
    import traceback
    spec = json.loads(Path(spec_path).read_text())
    try:
        res = _worker_run(spec)
    except Exception as exc:  # noqa: BLE001
        res = dict(ok=False, error=f'{type(exc).__name__}: {exc} | {traceback.format_exc()[-500:]}')
    Path(out_path).write_text(json.dumps(res))
    return 0 if res.get('ok') else 1


def main(argv=None):
    if argv is None:
        argv = sys.argv[1:]
    if len(argv) == 3 and argv[0] == '--_sim-worker':
        return _worker_cli(argv[1], argv[2])

    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--dist', type=Path, required=True, help='Packed release DIST_DIR to audit and rehearse')
    parser.add_argument('--prev-dist', type=Path, help='Previous release DIST_DIR for 2-pass OTA rehearsal (Sim 4)')
    parser.add_argument('--bundles', type=Path, help='Optional per-OS host .zip bundles directory to audit in G6')
    parser.add_argument('--kc', type=Path, help='Boot kernelcollection.bin / kernel.img for G4 GPU ABI v6 match')
    parser.add_argument('--strict-zero-proxy', action='store_true', help='Fail Sim 6 on unmirrored unpinned endpoints')
    parser.add_argument('--json', action='store_true', help='Emit machine-readable JSON report')
    args = parser.parse_args(argv)

    for label, path in (('--dist', args.dist), ('--prev-dist', args.prev_dist), ('--bundles', args.bundles)):
        if path is not None and not path.is_dir():
            print(f'rehearse-release.py: {label} directory not found: {path}', file=sys.stderr)
            return 2
    if args.kc is not None and not args.kc.is_file():
        print(f'rehearse-release.py: --kc file not found: {args.kc}', file=sys.stderr)
        return 2

    try:
        report = rehearse(
            args.dist, args.prev_dist, args.kc,
            strict_zero_proxy=args.strict_zero_proxy,
            bundles_dir=args.bundles,
        )
    except (OSError, ValueError, struct.error, lzma.LZMAError) as exc:
        print(f'rehearse-release.py: FATAL: {exc}', file=sys.stderr)
        return 2

    if args.json:
        print(json.dumps(report, indent=2))
    else:
        print_report(report)
    return 0 if report['ok'] else 1


if __name__ == '__main__':
    sys.exit(main())
