#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Clone a captured 27.3 camera approval into a volatile test seed.

Input is private evidence from a genuine approval, never a checked-in template.
No signing, activation, TCC, CSR or launchd override changes happen here.
stage.py calls prepare() after verifying the final signed package, then seed().
"""
import copy
import hashlib
import json
import os
import plistlib
import re
import struct
import uuid
from pathlib import Path
from xml.parsers.expat import ExpatError

REPO = Path(__file__).resolve().parents[3]
TEAM_ENV = 'PIANO_CAMERA_TEAM'
TEAM_FILE_ENV = 'PIANO_CAMERA_TEAM_FILE'
TEAM_RE = re.compile(r'[A-Z0-9]{10}')


def configured_team():
    """The Team ID from PIANO_CAMERA_TEAM or a local config file, else None (no personal literal in the repository)."""
    value = os.environ.get(TEAM_ENV)
    if value is None:
        explicit = os.environ.get(TEAM_FILE_ENV)
        paths = (Path(explicit),) if explicit else (REPO / 'private/camera-team', Path.home() / '.config/piano/camera-team')
        for path in paths:
            if path.is_file():
                value = path.read_text()
                break
    if value is None:
        return None
    team = value.strip()
    if not TEAM_RE.fullmatch(team):
        raise SystemExit('camera approval: PIANO_CAMERA_TEAM / local camera-team config must be a 10-character Apple Team ID')
    return team


def team_id():
    team = configured_team()
    if team is None:
        raise SystemExit('camera approval: set PIANO_CAMERA_TEAM or write the Team ID in private/camera-team')
    return team


TEAM = configured_team()
HOST = 'com.unixnu.PianoCamera'
EXT = HOST + '.Extension'
APP = '/Applications/PianoCamera.app'
ROOT = '/Library/SystemExtensions'
EXTNAME = EXT + '.systemextension'
ORIGIN = APP + '/Contents/Library/SystemExtensions/' + EXTNAME
HEADER_KEYS = {'version', 'extensions', 'extensionPolicies', 'developerMode', 'bootUUID'}
NO_TEAM = '!none'   # sysextd's own word for code without a Team ID; '' would be a team with an empty name (W-515)
ENTRY_KEYS = {'uniqueID', 'teamID', 'identifier', 'bundleVersion', 'categories', 'originPath', 'container',
              'stagedBundleURL', 'stagedCdhashes', 'state', 'references', 'relatedKernelExtension',
              'additionalLaunchdPlistEntries', 'containingAppPath', 'stagedCdhash'}
META = re.compile(r'^(/Library/SystemExtensions(?:/[^\n|]*)?) \| size=(\d+) mode=([0-7]+) uid=(\d+) gid=(\d+) mtime=\d+$')
HEX = re.compile(r'[0-9a-f]{40}')


def require(condition, message):
    if not condition:
        raise SystemExit('camera approval: ' + message)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def read_plist(data, label):
    try:
        return plistlib.loads(data)
    except (ValueError, OverflowError, plistlib.InvalidFileException, RecursionError, ExpatError):
        raise SystemExit('camera approval: invalid ' + label) from None


def unarchive(data):
    """Decode only the dictionary/string/Boolean graph used by CMIO launch extras."""
    require(isinstance(data, bytes), 'invalid launch archive data')
    a = read_plist(data, 'launch archive')
    require(isinstance(a, dict) and a.get('$archiver') == 'NSKeyedArchiver' and a.get('$version') == 100000,
            'unknown launch archive')
    objects, top = a.get('$objects'), a.get('$top')
    require(isinstance(objects, list) and isinstance(top, dict) and set(top) == {'root'}, 'invalid archive root')

    def resolve(value, active=(), depth=0):
        require(depth < 32, 'launch archive nesting exceeds CMIO schema')
        index = value.data if isinstance(value, plistlib.UID) else value.get('CF$UID') if isinstance(value, dict) else None
        if index is not None:
            require(not isinstance(value, dict) or set(value) == {'CF$UID'}, 'invalid archive reference object')
            require(type(index) is int and 0 <= index < len(objects) and index not in active, 'invalid archive reference')
            return resolve(objects[index], (*active, index), depth + 1)
        if isinstance(value, dict):
            require(set(value) == {'$class', 'NS.keys', 'NS.objects'}, 'unknown launch archive object')
            cls = value['$class']
            class_index = cls.data if isinstance(cls, plistlib.UID) else cls.get('CF$UID') if isinstance(cls, dict) else None
            require(type(class_index) is int and 0 <= class_index < len(objects) and objects[class_index] == {
                '$classes': ['NSDictionary', 'NSObject'], '$classname': 'NSDictionary'}, 'unknown archive dictionary class')
            keys, values = value['NS.keys'], value['NS.objects']
            require(isinstance(keys, list) and isinstance(values, list) and len(keys) == len(values),
                    'invalid archive dictionary arrays')
            pairs = [(resolve(k, active, depth + 1), resolve(v, active, depth + 1)) for k, v in zip(keys, values)]
            require(all(isinstance(k, str) for k, _ in pairs) and len(dict(pairs)) == len(pairs), 'archive keys invalid')
            return dict(pairs)
        require(type(value) in (str, bool), 'unknown launch archive value')
        return value

    return resolve(top['root'])


_UNSET = object()


def expected_extras(info, team=_UNSET):
    require(isinstance(info, dict) and isinstance(info.get('CMIOExtension'), dict), 'missing signed CMIO metadata')
    if team is _UNSET:
        team = team_id()
    service = info['CMIOExtension'].get('CMIOExtensionMachServiceName')
    expected = (team + '.' if team else '') + EXT + '.service'
    require(service == expected, 'signed Mach service differs')
    return {'LaunchEvents': {'com.apple.cmio.registerassistantservice.system-extensions.matching': {
                EXT: {'CMIOExtensionBundleIdentifier': EXT}}},
            'ProcessType': 'Interactive', 'MachServices': {service: True}}


def archive(value):
    """Encode CMIO launchd extras in the exact NSKeyedArchiver dictionary graph sysextd writes."""
    objects = ['$null', {'$classes': ['NSDictionary', 'NSObject'], '$classname': 'NSDictionary'}]

    def add(item):
        require(isinstance(item, (dict, str, bool)), 'unsupported launch archive value')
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
    data = plistlib.dumps({'$archiver': 'NSKeyedArchiver', '$version': 100000, '$top': {'root': root},
                           '$objects': objects}, fmt=plistlib.FMT_BINARY)
    require(unarchive(data) == value, 'launch archive round-trip mismatch')
    return data


def macho_signature(data):
    """Extract (cdhash_hex, team_or_None) from a thin arm64 Mach-O's SHA-256 CodeDirectory."""
    require(isinstance(data, (bytes, bytearray)) and len(data) >= 32 and data[:4] == b'\xcf\xfa\xed\xfe',
            'not a thin 64-bit Mach-O')
    _, cputype, cpusubtype, _, ncmds = struct.unpack_from('<5I', data, 0)
    require(cputype == 16777228 and (cpusubtype & 0xff) == 0, 'expected arm64 Mach-O')
    offset = 32
    for _ in range(ncmds):
        require(offset + 8 <= len(data), 'truncated Mach-O load commands')
        cmd, cmdsize = struct.unpack_from('<2I', data, offset)
        require(cmdsize >= 8 and offset + cmdsize <= len(data), 'invalid Mach-O load command size')
        if cmd == 0x1d:
            start, size = struct.unpack_from('<2I', data, offset + 8)
            require(start + size <= len(data) and size >= 12, 'truncated LC_CODE_SIGNATURE')
            blob = bytes(data[start:start + size])
            magic, _, count = struct.unpack_from('>3I', blob, 0)
            require(magic == 0xfade0cc0 and 12 + 8 * count <= len(blob), 'invalid embedded signature superblob')
            for index in range(count):
                _, child = struct.unpack_from('>2I', blob, 12 + 8 * index)
                require(child + 44 <= len(blob), 'truncated code signature slot')
                cd_magic, cd_length, version = struct.unpack_from('>3I', blob, child)
                if cd_magic == 0xfade0c02 and blob[child + 37] == 2:
                    require(child + cd_length <= len(blob), 'truncated SHA-256 CodeDirectory')
                    cdhash = hashlib.sha256(blob[child:child + cd_length]).digest()[:20].hex()
                    team = None
                    if version >= 0x20200 and cd_length >= 52:
                        team_off, = struct.unpack_from('>I', blob, child + 48)
                        if team_off:
                            require(team_off < cd_length, 'invalid CodeDirectory team offset')
                            end = blob.find(b'\0', child + team_off, child + cd_length)
                            require(end > child + team_off, 'unterminated CodeDirectory team ID')
                            raw_team = blob[child + team_off:end].decode('ascii', 'replace')
                            require(TEAM_RE.fullmatch(raw_team), 'invalid CodeDirectory team ID')
                            team = raw_team
                    return cdhash, team
            raise SystemExit('camera approval: no SHA-256 CodeDirectory')
        offset += cmdsize
    raise SystemExit('camera approval: unsigned Mach-O')


def staged_uuid(ext_cdhash, host_cdhash):
    require(HEX.fullmatch(ext_cdhash) and HEX.fullmatch(host_cdhash), 'invalid CDHash for staging UUID')
    return str(uuid.uuid5(uuid.NAMESPACE_URL, f'unixnu-piano-camera:{ext_cdhash}:{host_cdhash}')).upper()


def synthesize_entry(info, ext_cdhash, host_cdhash, team=None):
    """Build a pre-approved 27.3 sysextd extension record directly from the signed bundle metadata."""
    require(team is None or TEAM_RE.fullmatch(team), 'invalid Team ID')
    version_keys = ('CFBundleShortVersionString', 'CFBundleVersion')
    require(all(isinstance(info.get(key), str) and info[key] for key in version_keys), 'invalid signed bundle version')
    extras = expected_extras(info, team)
    uid = staged_uuid(ext_cdhash, host_cdhash)
    staged_path = f'{ROOT}/{uid}/{EXTNAME}'
    team_str = team or NO_TEAM
    return {
        'uniqueID': uid,
        'teamID': team_str,
        'identifier': EXT,
        'bundleVersion': {key: info[key] for key in version_keys},
        'categories': ['com.apple.system_extension.cmio'],
        'originPath': ORIGIN,
        'container': {'bundlePath': APP},
        'stagedBundleURL': {'relative': f'file://{staged_path}/'},
        'stagedCdhashes': {ext_cdhash: {'cputype': 16777228, 'cpusubtype': 0}},
        'stagedCdhash': ext_cdhash,
        'state': 'activated_enabled',
        'references': [{'appRef': f'file://{APP}/', 'teamID': team_str, 'appIdentifier': HOST}],
        'additionalLaunchdPlistEntries': archive(extras),
    }


def synthesize(package, package_record=None, boot_uuid='00000000-0000-0000-0000-000000000000'):
    """Prepare the pre-approved /Library/SystemExtensions tree directly from PianoCamera.app without a private capture."""
    package = Path(package)
    host_app = package / 'PianoCamera.app'
    bundle = package / ORIGIN.removeprefix('/Applications/')
    host_bin = host_app / 'Contents/MacOS/PianoCamera'
    ext_bin = bundle / 'Contents/MacOS' / EXT
    require(host_bin.is_file() and ext_bin.is_file() and not host_bin.is_symlink() and not ext_bin.is_symlink(),
            'missing PianoCamera host or extension executable')
    ext_bytes = ext_bin.read_bytes()
    host_bytes = host_bin.read_bytes()
    ext_cdhash, ext_team = macho_signature(ext_bytes)
    host_cdhash, host_team = macho_signature(host_bytes)
    require(ext_team == host_team, 'host and extension Team IDs differ')
    if package_record is not None:
        binaries = {e['identifier']: e for e in package_record['executables']}
        require(binaries[EXT]['cdhash'] == ext_cdhash and binaries[HOST]['cdhash'] == host_cdhash,
                'package_record CDHash differs from Mach-O CodeDirectory')
        require(binaries[EXT].get('team') == ext_team and binaries[HOST].get('team') == host_team,
                'package_record signer differs from Mach-O CodeDirectory')
        require(digest(ext_bytes) == binaries[EXT]['sha256'], 'extension SHA-256 differs from package_record')
    info = read_plist((bundle / 'Contents/Info.plist').read_bytes(), 'signed Info.plist')
    require(info.get('CFBundleExecutable', EXT) == EXT, 'unexpected signed executable name')
    entry = synthesize_entry(info, ext_cdhash, host_cdhash, ext_team)
    uid = entry['uniqueID']
    staged_path = f'{ROOT}/{uid}/{EXTNAME}'
    db = {
        'version': 1,
        'developerMode': False,
        'extensionPolicies': [],
        'bootUUID': boot_uuid,
        'extensions': [entry],
    }
    tree = {}
    root_modes = {
        ROOT: 0o755,
        f'{ROOT}/.staging': 0o700,
        f'{ROOT}/{uid}': 0o755,
        staged_path: 0o755,
    }
    for sub in sorted(bundle.rglob('*')):
        require(not sub.is_symlink(), 'symlink in signed bundle')
        rel = sub.relative_to(bundle).as_posix()
        dest = f'{staged_path}/{rel}'
        if sub.is_dir():
            root_modes[dest] = 0o755
        elif sub.is_file():
            mode = 0o755 if rel == f'Contents/MacOS/{EXT}' else 0o644
            tree[dest] = (sub.read_bytes(), mode)
    require(f'{staged_path}/Contents/Info.plist' in tree and f'{staged_path}/Contents/MacOS/{EXT}' in tree,
            'incomplete extension bundle')
    db_bytes = plistlib.dumps(db, fmt=plistlib.FMT_XML, sort_keys=False)
    tree[f'{ROOT}/db.plist'] = (db_bytes, 0o644)
    return {
        'tree': tree,
        'modes': root_modes,
        'record': {
            'format': 1,
            'synthesized': True,
            'team': ext_team or '',
            'staged_cdhash': ext_cdhash,
            'staged_path': staged_path,
            'database_sha256': digest(db_bytes),
            'files': {p: digest(data) for p, (data, _) in sorted(tree.items())},
        },
    }


def load_capture(folder, team=_UNSET):
    """Every key is retained; unfamiliar schema or incomplete capture fails closed."""
    if team is _UNSET:
        team = team_id()
    def same_team(value):
        if team is None:
            return value in (NO_TEAM, '', None)
        return value == team
    folder = Path(folder)
    evidence = {}
    captured = {}
    for name, positive in [('sysext-db.xml', b'<plist'), ('sysext-staged-tree.txt', b'staged tree capture complete'),
                           ('sysext-changed-files.txt', b'post-approval changes capture complete'),
                           ('sysext-marker.txt', b'sysext marker ready'), ('sysext-before.txt', b'SystemExtensions')]:
        data = (folder / name).read_bytes()
        require(positive in data, 'incomplete capture: ' + name)
        evidence[name] = digest(data)
        captured[name] = data
    db = read_plist(captured['sysext-db.xml'], 'database plist')
    require(isinstance(db, dict) and set(db) <= HEADER_KEYS, 'unknown database header keys')
    require(type(db.get('version')) is int and db['version'] == 1, 'database version is not 1')
    require(db.get('developerMode') is False, 'capture used developer mode')
    require(db.get('extensionPolicies', []) == [], 'capture contains MDM policies')
    extensions = db.get('extensions')
    require(isinstance(extensions, list) and len(extensions) == 1, 'capture must contain only this camera extension')
    e = extensions[0]
    require(isinstance(e, dict) and set(e) <= ENTRY_KEYS, 'invalid extension record')
    required = {'uniqueID', 'teamID', 'identifier', 'bundleVersion', 'categories', 'originPath', 'state',
                'references', 'stagedBundleURL', 'additionalLaunchdPlistEntries'}
    require(required <= set(e), 'incomplete extension record')
    require(same_team(e['teamID']) and e['identifier'] == EXT and e['state'] == 'activated_enabled', 'capture is not approved B-TC')
    require(e['categories'] == ['com.apple.system_extension.cmio'], 'unexpected category')
    require(e['originPath'] == ORIGIN, 'origin path differs')
    version = e['bundleVersion']
    require(isinstance(version, dict) and set(version) == {'CFBundleShortVersionString', 'CFBundleVersion'} and
            all(isinstance(value, str) and value for value in version.values()), 'invalid version fields')
    if 'container' in e:
        require(e['container'] == {'bundlePath': APP}, 'unknown container fields')
    if 'containingAppPath' in e:
        require(e['containingAppPath'] == APP, 'legacy container path differs')
    require('container' in e or 'containingAppPath' in e, 'no container app')
    require('relatedKernelExtension' not in e, 'capture has a related kernel extension')
    refs = e['references']
    require(isinstance(refs, list) and len(refs) == 1, 'expected one containing-app reference')
    ref = refs[0]
    require(isinstance(ref, dict) and set(ref) <= {'appRef', 'teamID', 'appIdentifier'} and
            {'teamID', 'appIdentifier'} <= set(ref), 'invalid reference fields')
    require(same_team(ref['teamID']) and ref['appIdentifier'] == HOST, 'reference identity differs')
    e['teamID'] = ref['teamID'] = team or NO_TEAM
    require('appRef' not in ref or isinstance(ref['appRef'], str) and ref['appRef'].startswith('file:///'), 'unknown app reference')
    require(isinstance(e['uniqueID'], str), 'invalid staged UUID')
    try:
        old_id = str(uuid.UUID(e['uniqueID'])).upper()
    except ValueError:
        raise SystemExit('camera approval: invalid staged UUID') from None
    # PropertyListEncoder uses URL's keyed Codable form (JSONEncoder's URL
    # string special case is different). Absolute file URLs have no base key.
    old_path = ROOT + '/' + old_id + '/' + EXTNAME
    staged_url = e['stagedBundleURL']
    require(isinstance(staged_url, dict) and set(staged_url) == {'relative'} and
            staged_url['relative'] in ('file://' + old_path, 'file://' + old_path + '/'), 'staged URL and UUID disagree')
    hashes = e.get('stagedCdhashes', {})
    require(isinstance(hashes, dict), 'invalid staged CDHash records')
    if hashes:
        require(len(hashes) == 1, 'expected one architecture')
        old_hash, arch = next(iter(hashes.items()))
        require(HEX.fullmatch(old_hash) and arch == {'cputype': 16777228, 'cpusubtype': 0}, 'expected arm64 hash record')
    else:
        old_hash = e.get('stagedCdhash', '')
        require(isinstance(old_hash, str) and HEX.fullmatch(old_hash), 'no staged CDHash')
    require('stagedCdhash' not in e or e['stagedCdhash'] == old_hash, 'legacy and per-arch hashes disagree')
    try:
        texts = {name: data.decode() for name, data in captured.items() if name.endswith('.txt')}
    except UnicodeDecodeError:
        raise SystemExit('camera approval: invalid capture text') from None
    text = texts['sysext-staged-tree.txt']
    boots = []
    for name in ('sysext-marker.txt', 'sysext-staged-tree.txt', 'sysext-changed-files.txt'):
        ids = re.findall(r'^[0-9A-Fa-f]{8}(?:-[0-9A-Fa-f]{4}){3}-[0-9A-Fa-f]{12}$', texts[name], re.M)
        require(len(ids) == 1, 'missing/ambiguous boot identity: ' + name)
        boots.append(ids[0].upper())
    require(len(set(boots)) == 1, 'capture spans different boots')
    require('CDHash=' + old_hash in text, 'captured codesign hash differs from database')
    metadata = {}
    for line in text.splitlines():
        match = META.fullmatch(line)
        if match:
            name, size, mode, uid, gid = match.groups()
            require('..' not in Path(name).parts and (name in (ROOT, ROOT + '/.staging', ROOT + '/db.plist', ROOT + '/' + old_id)
                    or name.startswith(old_path + '/') or name == old_path), 'unexpected staged path')
            require(name not in metadata, 'duplicate tree metadata')
            metadata[name] = {'size': int(size), 'mode': int(mode, 8), 'uid': int(uid), 'gid': int(gid)}
    require(all(p in metadata for p in (ROOT, ROOT + '/.staging', ROOT + '/db.plist', old_path)), 'missing directory stat capture')
    require(all(v['uid'] == 0 and v['gid'] == 0 for v in metadata.values()), 'staged tree is not root:wheel')
    sums = {}
    for line in text.splitlines():
        match = re.fullmatch(r'([0-9a-f]{64})  (/Library/SystemExtensions/.*)', line)
        if match:
            sums[match[2]] = match[1]
    require(old_path + '/Contents/MacOS/' + EXT in sums, 'missing staged executable SHA-256')
    return db, old_path, metadata, sums, evidence


def differences(before, after, path=''):
    """A field-by-field audit. No wildcard exclusions or ignored subtrees."""
    if type(before) is not type(after):
        return [path]
    if isinstance(before, dict):
        return [p for k in sorted(before.keys() | after.keys()) for p in (
            [path + '/' + k] if k not in before or k not in after else differences(before[k], after[k], path + '/' + k))]
    if isinstance(before, list):
        if len(before) != len(after):
            return [path]
        return [p for i, (a, b) in enumerate(zip(before, after)) for p in differences(a, b, path + '/' + str(i))]
    return [] if before == after else [path]


def prepare(folder, package, package_record):
    db, old_path, metadata, sums, evidence = None, None, None, None, None
    binaries = {e['identifier']: e for e in package_record['executables']}
    teams = {binaries[EXT].get('team'), binaries[HOST].get('team')}
    require(len(teams) == 1, 'final package signer differs')
    team = next(iter(teams))
    if team is not None:
        require(team == team_id(), 'final package signer differs')
    db, old_path, metadata, sums, evidence = load_capture(folder, team)
    bundle = Path(package) / ORIGIN.removeprefix('/Applications/')
    info = read_plist((bundle / 'Contents/Info.plist').read_bytes(), 'signed Info.plist')
    extras = expected_extras(info, team)
    require(info.get('CFBundleExecutable', EXT) == EXT, 'unexpected signed executable name')
    version_keys = ('CFBundleShortVersionString', 'CFBundleVersion')
    require(all(isinstance(info.get(key), str) and info[key] for key in version_keys), 'invalid signed bundle version')
    require(binaries[EXT]['arch'] == 'arm64', 'final extension architecture differs')
    cdhash = binaries[EXT]['cdhash']
    require(HEX.fullmatch(cdhash), 'invalid final CDHash')
    executable = bundle / 'Contents/MacOS' / EXT
    require(digest(executable.read_bytes()) == binaries[EXT]['sha256'], 'final executable differs from signed package record')
    original = copy.deepcopy(db)
    e = db['extensions'][0]
    require(unarchive(e['additionalLaunchdPlistEntries']) == extras, 'launch archive differs from signed package')
    # Identity changes allocate a new staging directory. The paired fields always move together.
    new_id = str(uuid.uuid5(uuid.NAMESPACE_URL, 'unixnu-piano-camera:' + cdhash + ':' + binaries[HOST]['cdhash'])).upper()
    new_path = ROOT + '/' + new_id + '/' + EXTNAME
    e['uniqueID'] = new_id
    slash = '/' if e['stagedBundleURL']['relative'].endswith('/') else ''
    e['stagedBundleURL'] = {'relative': 'file://' + new_path + slash}
    e['bundleVersion'] = {key: info[key] for key in version_keys}
    if 'stagedCdhashes' in e:
        e['stagedCdhashes'] = {cdhash: {'cputype': 16777228, 'cpusubtype': 0}}
    if 'stagedCdhash' in e:
        e['stagedCdhash'] = cdhash
    # File reference IDs are volume-local. The daemon's string factory resolves this
    # path URL on the target volume; a host .file/id URL must never be copied.
    if 'appRef' in e['references'][0]:
        e['references'][0]['appRef'] = 'file://' + APP + '/'
    changes = differences(original, db)
    allowed = {'/extensions/0/uniqueID', '/extensions/0/stagedBundleURL/relative', '/extensions/0/stagedCdhash',
               '/extensions/0/references/0/appRef', '/extensions/0/bundleVersion/CFBundleVersion',
               '/extensions/0/bundleVersion/CFBundleShortVersionString'}
    allowed.update('/extensions/0/stagedCdhashes/' + h for h in (original['extensions'][0].get('stagedCdhashes', {}) | e.get('stagedCdhashes', {})))
    require(set(changes) <= allowed, 'unexplained database field changes: ' + repr(set(changes) - allowed))
    tree = {}
    captured_files = {p.removeprefix(old_path + '/'): h for p, h in sums.items() if p.startswith(old_path + '/')}
    files = {p.relative_to(bundle).as_posix(): p for p in bundle.rglob('*') if p.is_file()}
    require(set(files) == set(captured_files), 'final bundle tree differs from genuine staged layout')
    root_modes = {}
    old_parent = old_path.rsplit('/', 1)[0]
    for path, meta in metadata.items():
        if path == ROOT or path == ROOT + '/.staging':
            root_modes[path] = meta['mode']
        elif path == old_parent or path == old_path or path.startswith(old_path + '/'):
            dest = ROOT + '/' + new_id + path.removeprefix(old_parent)
            root_modes[dest] = meta['mode']
    for inside, path in files.items():
        require(not path.is_symlink(), 'symlink in signed bundle')
        captured = metadata.get(old_path + '/' + inside)
        require(captured is not None and captured['mode'] in (0o644, 0o755), 'missing/unsafe file mode: ' + inside)
        tree[new_path + '/' + inside] = (path.read_bytes(), captured['mode'])
    tree[ROOT + '/db.plist'] = (plistlib.dumps(db, fmt=plistlib.FMT_XML, sort_keys=False), metadata.get(ROOT + '/db.plist', {}).get('mode', 0o644))
    require(tree[ROOT + '/db.plist'][1] == 0o644, 'unexpected database mode')
    return {'tree': tree, 'modes': root_modes, 'record': {'format': 1, 'captured_evidence': evidence,
            'staged_cdhash': cdhash, 'staged_path': new_path, 'derived_fields': changes,
            'preserved_fields': sorted(ENTRY_KEYS & set(e) - {p.split('/')[3] for p in changes}),
            'database_sha256': digest(tree[ROOT + '/db.plist'][0]),
            'files': {p: digest(data) for p, (data, _) in tree.items()}}}


def seed(mount, prepared):
    mount = Path(mount)
    database = ROOT + '/db.plist'
    for path in prepared['tree'].keys() | prepared['modes'].keys():
        dest = mount / path.lstrip('/')
        require(not any(p.is_symlink() for p in (dest, *dest.parents) if p.is_relative_to(mount)), 'symlink in seed destination')
        if path in prepared['tree']:
            require(not dest.exists(), 'seed file already exists: ' + path)
        else:
            require(not dest.exists() or dest.is_dir(), 'expected seed directory: ' + path)

    def write(path):
        data, mode = prepared['tree'][path]
        dest = mount / path.lstrip('/')
        dest.parent.mkdir(parents=True, exist_ok=True)
        with dest.open('xb') as file:
            file.write(data)
        os.chmod(dest, mode)
        require(digest(dest.read_bytes()) == digest(data), 'seed write differs: ' + path)

    for path in prepared['tree']:
        if path != database:
            write(path)
    for path, mode in prepared['modes'].items():
        dest = mount / path.lstrip('/')
        if path not in prepared['tree']:
            dest.mkdir(parents=True, exist_ok=True)
        os.chmod(dest, mode)
    write(database)
    return prepared['record']


if __name__ == '__main__':
    import argparse
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('capture', type=Path)
    a = p.parse_args()
    db, _, _, _, evidence = load_capture(a.capture)
    print(json.dumps({'header_keys': sorted(db), 'extension_keys': sorted(db['extensions'][0]),
                      'decoded_launch_entries': unarchive(db['extensions'][0]['additionalLaunchdPlistEntries']),
                      'evidence': evidence}, indent=2))
