# SPDX-License-Identifier: BSD-2-Clause-Patent
"""This repository's programs (tooling/userland) in a new Data volume and beside an installed one. The release has them as the package its
own updater installs: userland-update.tar, whose files manifest.tsv names, and apply-update.sh, which holds the package's digest.

The donor's programs are in a volume of their own beside the kernel (image/build_volumes.py project). Ours are files of the Data volume
that install.sh keeps in place at every start, so a new Data volume gets them in the overlay, and an installed one from macOS's own
updater after the restart."""
import hashlib
import io
from pathlib import Path
import plistlib
import re
import struct
import tarfile
import uuid

STAGE = 'private/var/piano/userland'   # tooling/userland/stage.py --staging
BOOTSTRAP = 'Library/LaunchDaemons/com.unixnu.piano-userland-bootstrap.plist'   # stage.py SEED_BOOTSTRAP
PACKAGE, APPLY, SUMS = 'userland-update.tar', 'apply-update.sh', 'SHA256SUMS'


def digest(data):
    return hashlib.sha256(data).hexdigest()


def read(package):
    """{path in the stage: (bytes, mode)} of the package PACKAGE, each file as its SHA256SUMS lists it."""
    with tarfile.open(package) as tar:
        members = [m for m in tar if m.isfile()]
        top = {m.name.removeprefix('./').split('/', 1)[0] for m in members}
        prefix = f'{top.pop()}/' if len(top) == 1 else ''
        files = {m.name.removeprefix('./').removeprefix(prefix): (tar.extractfile(m).read(), m.mode & 0o777) for m in members}
    if SUMS not in files:
        raise ValueError(f'{Path(package).name} has no {SUMS}')
    listed = dict(reversed(line.split('  ', 1)) for line in files[SUMS][0].decode().splitlines())
    if listed != {name: digest(data) for name, (data, _) in files.items() if name != SUMS}:
        raise ValueError(f'{Path(package).name} differs from its {SUMS}')
    return files


def rows(files):
    """The manifest's rows: unit, kind, on, mode, owner, group, sha256, staged path, destination, label."""
    lines = files['manifest.tsv'][0].decode().splitlines()
    return [line.split('\t') for line in lines if line and not line.startswith('#')]


def stage(files):
    """The stage's name: the hash of its own list, as tooling/update/piano-update.sh stage() has it."""
    return digest(files[SUMS][0])


def unpack(files, directory):
    """The files in DIRECTORY, for the scan of their code directories."""
    for name, (data, mode) in files.items():
        path = Path(directory) / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        path.chmod(mode)


def gpu_driver_fingerprint(files):
    """Pre-compute piano-iconcache-sync's Metal driver fingerprint so first boot keeps its freshly built IconServices cache."""
    bundles = {
        f'{prefix}/{name}.bundle/Contents/MacOS/{binary}'
        for name in ('NativeAdrenoMetal', 'NativeAdrenoMetal6')
        for prefix in (
            '/System/Library/Extensions', '/Library/GPUBundles', '/Library/Application Support/MetalDrivers',
            '/private/var/ngpu/app-library/Frameworks', '/private/var/ngpu/addons', '/private/var/piano/direct-pure',
        )
        for binary in ('NativeAdrenoMetal', 'libpiano_a830_direct.dylib')
    }
    entries = sorted({
        f'{Path(destination).name}:{sha256}'
        for _, kind, on, _, _, _, sha256, _, destination, _ in rows(files)
        if on == '1' and kind == 'file' and destination in bundles
    })
    if not entries:
        return None
    return digest(('\n'.join(entries) + '\n').encode()) + '\n'


def launchd_disabled_plist(files):
    """Pre-seed unconditional system launchd disables from piano-disabled-jobs so first boot skips crashing SEP/SSO daemons."""
    staged = next((s for _, kind, on, _, _, _, _, s, dest, _ in rows(files)
                   if on == '1' and kind == 'file' and dest == '/usr/local/libexec/piano-disabled-jobs'), None)
    if not staged or staged not in files:
        return None
    disabled = {}
    for raw in files[staged][0].decode('utf-8', errors='ignore').splitlines():
        line = raw.split('#', 1)[0].strip()
        if not line:
            continue
        parts = line.split()
        # Only unconditional system-domain labels go into system disabled.plist; IOKit-conditional and gui/ rows run at boot.
        if len(parts) == 1 and not parts[0].startswith('gui/'):
            disabled[parts[0]] = True
    return plistlib.dumps(disabled, fmt=plistlib.FMT_BINARY) if disabled else None


_CAMERA_HOST = 'com.unixnu.PianoCamera'
_CAMERA_EXT = _CAMERA_HOST + '.Extension'
_CAMERA_APP = '/Applications/PianoCamera.app'
_CAMERA_ORIGIN = f'{_CAMERA_APP}/Contents/Library/SystemExtensions/{_CAMERA_EXT}.systemextension'
_SYSEXT_ROOT = 'Library/SystemExtensions'
_TEAM_RE = re.compile(r'[A-Z0-9]{10}')


def _archive_cmio_extras(value):
    objects = ['$null', {'$classes': ['NSDictionary', 'NSObject'], '$classname': 'NSDictionary'}]

    def add(item):
        index = len(objects)
        objects.append(None)
        if isinstance(item, dict):
            keys = [add(k) for k in item]
            vals = [add(v) for v in item.values()]
            objects[index] = {'$class': plistlib.UID(1), 'NS.keys': keys, 'NS.objects': vals}
        else:
            objects[index] = item
        return plistlib.UID(index)

    root = add(value)
    return plistlib.dumps({'$archiver': 'NSKeyedArchiver', '$version': 100000, '$top': {'root': root},
                           '$objects': objects}, fmt=plistlib.FMT_BINARY)


def _macho_cdhash_and_team(data):
    if len(data) < 32 or data[:4] != b'\xcf\xfa\xed\xfe':
        return None
    _, cputype, cpusubtype, _, ncmds = struct.unpack_from('<5I', data, 0)
    if cputype != 16777228 or (cpusubtype & 0xff) != 0:
        return None
    off = 32
    for _ in range(ncmds):
        if off + 8 > len(data):
            return None
        cmd, cmdsize = struct.unpack_from('<2I', data, off)
        if cmdsize < 8 or off + cmdsize > len(data):
            return None
        if cmd == 0x1d:
            start, size = struct.unpack_from('<2I', data, off + 8)
            if size < 12 or start + size > len(data):
                return None
            blob = data[start:start + size]
            magic, _, count = struct.unpack_from('>3I', blob, 0)
            if magic != 0xfade0cc0 or 12 + 8 * count > len(blob):
                return None
            for idx in range(count):
                _, child = struct.unpack_from('>2I', blob, 12 + 8 * idx)
                if child + 44 > len(blob):
                    return None
                cd_magic, cd_len, version = struct.unpack_from('>3I', blob, child)
                if cd_magic == 0xfade0c02 and blob[child + 37] == 2:
                    if child + cd_len > len(blob):
                        return None
                    cdhash = hashlib.sha256(blob[child:child + cd_len]).digest()[:20].hex()
                    team = ''
                    if version >= 0x20200 and cd_len >= 52:
                        team_off, = struct.unpack_from('>I', blob, child + 48)
                        if team_off:
                            end = blob.find(b'\0', child + team_off, child + cd_len)
                            if end <= child + team_off:
                                return None
                            raw_team = blob[child + team_off:end].decode('ascii', 'replace')
                            if not _TEAM_RE.fullmatch(raw_team):
                                return None
                            team = raw_team
                    return cdhash, team
            return None
        off += cmdsize
    return None


def camera_sysext_entries(files):
    """Pre-seed /Library/SystemExtensions/<UUID>/... and db.plist when PianoCamera.app is enabled in the manifest."""
    by_dest = {dest: files[staged][0] for _, kind, on, _, _, _, _, staged, dest, _ in rows(files)
               if on == '1' and kind == 'file' and staged in files}
    host_bin = by_dest.get(f'{_CAMERA_APP}/Contents/MacOS/PianoCamera')
    ext_bin = by_dest.get(f'{_CAMERA_ORIGIN}/Contents/MacOS/{_CAMERA_EXT}')
    info_bytes = by_dest.get(f'{_CAMERA_ORIGIN}/Contents/Info.plist')
    if not host_bin or not ext_bin or not info_bytes:
        return [], []
    host_sig = _macho_cdhash_and_team(host_bin)
    ext_sig = _macho_cdhash_and_team(ext_bin)
    if not host_sig or not ext_sig or host_sig[1] != ext_sig[1]:
        return [], []
    ext_cdhash, team = ext_sig
    host_cdhash, _ = host_sig
    info = plistlib.loads(info_bytes)
    service = (info.get('CMIOExtension') or {}).get('CMIOExtensionMachServiceName')
    expected_service = f'{team}.{_CAMERA_EXT}.service' if team else f'{_CAMERA_EXT}.service'
    if service != expected_service:
        return [], []
    short_ver = info.get('CFBundleShortVersionString')
    bundle_ver = info.get('CFBundleVersion')
    if not isinstance(short_ver, str) or not short_ver or not isinstance(bundle_ver, str) or not bundle_ver:
        return [], []
    db_team = team or '!none'   # sysextd's own word; '' would be a team with an empty name, which Piano Camera does not find (W-515)
    uid = str(uuid.uuid5(uuid.NAMESPACE_URL, f'unixnu-piano-camera:{ext_cdhash}:{host_cdhash}')).upper()
    staged_rel = f'{_SYSEXT_ROOT}/{uid}/{_CAMERA_EXT}.systemextension'
    extras = {
        'LaunchEvents': {
            'com.apple.cmio.registerassistantservice.system-extensions.matching': {
                _CAMERA_EXT: {'CMIOExtensionBundleIdentifier': _CAMERA_EXT}
            }
        },
        'ProcessType': 'Interactive',
        'MachServices': {expected_service: True},
    }
    db = {
        'version': 1,
        'developerMode': False,
        'extensionPolicies': [],
        'bootUUID': '00000000-0000-0000-0000-000000000000',
        'extensions': [{
            'uniqueID': uid,
            'teamID': db_team,
            'identifier': _CAMERA_EXT,
            'bundleVersion': {'CFBundleShortVersionString': short_ver, 'CFBundleVersion': bundle_ver},
            'categories': ['com.apple.system_extension.cmio'],
            'originPath': _CAMERA_ORIGIN,
            'container': {'bundlePath': _CAMERA_APP},
            'stagedBundleURL': {'relative': f'file:///{staged_rel}/'},
            'stagedCdhashes': {ext_cdhash: {'cputype': 16777228, 'cpusubtype': 0}},
            'stagedCdhash': ext_cdhash,
            'state': 'activated_enabled',
            'references': [{'appRef': f'file://{_CAMERA_APP}/', 'teamID': db_team, 'appIdentifier': _CAMERA_HOST}],
            'additionalLaunchdPlistEntries': _archive_cmio_extras(extras),
        }],
    }
    prefix = _CAMERA_ORIGIN + '/'
    file_entries = []
    for dest, data in sorted(by_dest.items()):
        if dest.startswith(prefix):
            inside = dest[len(prefix):]
            mode = 0o755 if inside == f'Contents/MacOS/{_CAMERA_EXT}' else 0o644
            file_entries.append((f'{staged_rel}/{inside}', data, mode))
    file_entries.append((f'{_SYSEXT_ROOT}/db.plist', plistlib.dumps(db, fmt=plistlib.FMT_XML, sort_keys=False), 0o644))
    dir_entries = [(_SYSEXT_ROOT, 0o755), (f'{_SYSEXT_ROOT}/.staging', 0o700), (f'{_SYSEXT_ROOT}/{uid}', 0o755),
                   (staged_rel, 0o755)]
    return dir_entries, file_entries


def add(overlay, files):
    """Append the programs to the overlay tar of a new Data volume: the stage, what it puts in place already in place, so that launchd
    and the window server find it at the first start, and the job that runs install.sh --boot at every start."""
    owners = {'root': 0, 'wheel': 0, 'admin': 80, 'staff': 20}
    job = plistlib.dumps({'Label': Path(BOOTSTRAP).stem, 'RunAtLoad': True,
                          'ProgramArguments': ['/bin/sh', '-c', f'sh /{STAGE}/install.sh --boot']})
    with tarfile.open(overlay, 'a') as tar:
        def put(name, data, mode, uid=0, gid=0):
            entry = tarfile.TarInfo(name)
            entry.mode, entry.uid, entry.gid, entry.size = mode, uid, gid, len(data)
            tar.addfile(entry, io.BytesIO(data))
        def put_dir(name, mode, uid=0, gid=0):
            entry = tarfile.TarInfo(name)
            entry.type = tarfile.DIRTYPE
            entry.mode, entry.uid, entry.gid, entry.size = mode, uid, gid, 0
            tar.addfile(entry)
        def put_link(name, target, mode, uid, gid):
            entry = tarfile.TarInfo(name)
            entry.type, entry.linkname = tarfile.SYMTYPE, target
            entry.mode, entry.uid, entry.gid = mode, uid, gid
            tar.addfile(entry)
        for name, (data, mode) in sorted(files.items()):
            put(f'{STAGE}/{name}', data, mode)
        has_fastrpc = False
        for unit, kind, on, mode, owner, group, sha256, staged, destination, _ in rows(files):
            if unit == 'piano-fastrpc-tools' and on == '1':
                has_fastrpc = True
            if on == '1' and {owner, group} <= owners.keys():
                # A link too: the Metal plugin's programs are links (stage.py gpu_app2_layer), and without them WindowServer finds no
                # Metal device at the first start, waits 30 s and aborts, until install.sh has made them (W-464).
                place, content = (put_link, files[staged][0].decode()) if kind == 'link' else (put, files[staged][0])
                place(destination.lstrip('/'), content, int(mode, 8), owners[owner], owners[group])
        if has_fastrpc:
            put_dir('usr/local/lib/piano-dsp', 0o775, owners['root'], owners['admin'])
        sysext_dirs, sysext_files = camera_sysext_entries(files)
        for dname, dmode in sysext_dirs:
            put_dir(dname, dmode)
        for fname, fdata, fmode in sysext_files:
            put(fname, fdata, fmode)
        if fp := gpu_driver_fingerprint(files):
            put('private/var/db/piano-userland/iconcache-sync/driver.sha256', fp.encode(), 0o644)
        if disabled_bytes := launchd_disabled_plist(files):
            put('private/var/db/com.apple.xpc.launchd/disabled.plist', disabled_bytes, 0o644)
        put(BOOTSTRAP, job, 0o644)
