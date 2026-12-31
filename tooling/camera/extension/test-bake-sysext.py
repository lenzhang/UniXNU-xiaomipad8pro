#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Host contract checks with synthetic approval data; not tablet qualification.

With --capture DIR --package DIR, also compare the genuine approval against
the final signed package, field by field, and write the audit to --record.
"""
import argparse
import copy
import importlib.util
import json
import os
import plistlib
import struct
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('bake', HERE / 'bake-sysext.py')
bake = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bake)


def archive(value):
    objects = ['$null']
    objects.append({'$classes': ['NSDictionary', 'NSObject'], '$classname': 'NSDictionary'})

    def add(value):
        index = len(objects)
        objects.append(None)
        if isinstance(value, dict):
            objects[index] = {'$class': plistlib.UID(1), 'NS.keys': [add(k) for k in value],
                              'NS.objects': [add(v) for v in value.values()]}
        else:
            objects[index] = value
        return plistlib.UID(index)

    root = add(value)
    return plistlib.dumps({'$archiver': 'NSKeyedArchiver', '$version': 100000, '$top': {'root': root},
                           '$objects': objects}, fmt=plistlib.FMT_BINARY)


def fixture(root):
    team = bake.team_id()
    capture, package = root / 'capture', root / 'package'
    capture.mkdir()
    bundle = package / bake.ORIGIN.removeprefix('/Applications/')
    (bundle / 'Contents/MacOS').mkdir(parents=True)
    info = {'CFBundleShortVersionString': '1.1', 'CFBundleVersion': '4',
            'CMIOExtension': {'CMIOExtensionMachServiceName': team + '.' + bake.EXT + '.service'}}
    (bundle / 'Contents/Info.plist').write_bytes(plistlib.dumps(info))
    (bundle / 'Contents/MacOS' / bake.EXT).write_bytes(b'synthetic final executable')
    old_hash = 'a' * 40
    old_id = '00000000-0000-4000-8000-000000000001'
    old_path = bake.ROOT + '/' + old_id + '/' + bake.EXTNAME
    db = {'version': 1, 'developerMode': False, 'extensionPolicies': [], 'bootUUID': 'old-test-boot', 'extensions': [{
        'uniqueID': old_id, 'teamID': team, 'identifier': bake.EXT,
        'bundleVersion': {'CFBundleShortVersionString': '1.1', 'CFBundleVersion': '3'},
        'categories': ['com.apple.system_extension.cmio'], 'originPath': bake.ORIGIN,
        'container': {'bundlePath': bake.APP}, 'stagedBundleURL': {'relative': 'file://' + old_path + '/'},
        'stagedCdhashes': {old_hash: {'cputype': 16777228, 'cpusubtype': 0}}, 'stagedCdhash': old_hash,
        'state': 'activated_enabled', 'references': [{'appRef': 'file:///.file/id=synthetic-old-volume/',
                'teamID': team, 'appIdentifier': bake.HOST}],
        'additionalLaunchdPlistEntries': archive(bake.expected_extras(info))}]}
    (capture / 'sysext-db.xml').write_bytes(plistlib.dumps(db))
    boot = '00000000-0000-4000-8000-000000000002'
    lines = [boot, 'CDHash=' + old_hash]
    paths = {bake.ROOT: 0o755, bake.ROOT + '/.staging': 0o700, bake.ROOT + '/db.plist': 0o644,
             bake.ROOT + '/' + old_id: 0o755, old_path: 0o755, old_path + '/Contents': 0o755,
             old_path + '/Contents/MacOS': 0o755, old_path + '/Contents/Info.plist': 0o644,
             old_path + '/Contents/MacOS/' + bake.EXT: 0o755}
    for path, mode in paths.items():
        lines.append(f'{path} | size=1 mode={mode:o} uid=0 gid=0 mtime=1')
    for path in ('Contents/Info.plist', 'Contents/MacOS/' + bake.EXT):
        lines.append('0' * 64 + '  ' + old_path + '/' + path)
    lines.append('staged tree capture complete')
    (capture / 'sysext-staged-tree.txt').write_text('\n'.join(lines))
    for name, text in [('sysext-changed-files.txt', 'post-approval changes capture complete'),
                       ('sysext-marker.txt', 'sysext marker ready'), ('sysext-before.txt', 'SystemExtensions')]:
        (capture / name).write_text((boot + '\n' if name != 'sysext-before.txt' else '') + text)
    record = {'executables': [{'identifier': bake.EXT, 'team': team, 'arch': 'arm64', 'cdhash': 'b' * 40,
                              'sha256': bake.digest((bundle / 'Contents/MacOS' / bake.EXT).read_bytes())},
                             {'identifier': bake.HOST, 'team': team, 'arch': 'arm64', 'cdhash': 'c' * 40}]}
    return capture, package, db, record


def adhoc_fixture(root):
    """A synthetic no-team approval capture and package (the ad-hoc prebuilt extension path)."""
    capture, package = root / "adhoc-capture", root / "adhoc-package"
    capture.mkdir(parents=True)
    bundle = package / bake.ORIGIN.removeprefix("/Applications/")
    (bundle / "Contents/MacOS").mkdir(parents=True)
    info = {"CFBundleShortVersionString": "1.1", "CFBundleVersion": "2",
            "CMIOExtension": {"CMIOExtensionMachServiceName": bake.EXT + ".service"}}
    (bundle / "Contents/Info.plist").write_bytes(plistlib.dumps(info))
    (bundle / "Contents/MacOS" / bake.EXT).write_bytes(b"synthetic ad-hoc executable")
    old_hash = "a" * 40
    old_id = "00000000-0000-4000-8000-000000000001"
    old_path = bake.ROOT + "/" + old_id + "/" + bake.EXTNAME
    db = {"version": 1, "developerMode": False, "extensionPolicies": [], "bootUUID": "old-test-boot", "extensions": [{
        "uniqueID": old_id, "teamID": "", "identifier": bake.EXT,
        "bundleVersion": {"CFBundleShortVersionString": "1.1", "CFBundleVersion": "1"},
        "categories": ["com.apple.system_extension.cmio"], "originPath": bake.ORIGIN,
        "container": {"bundlePath": bake.APP}, "stagedBundleURL": {"relative": "file://" + old_path + "/"},
        "stagedCdhashes": {old_hash: {"cputype": 16777228, "cpusubtype": 0}}, "stagedCdhash": old_hash,
        "state": "activated_enabled", "references": [{"appRef": "file:///.file/id=synthetic-old-volume/",
                "teamID": "", "appIdentifier": bake.HOST}],
        "additionalLaunchdPlistEntries": archive(bake.expected_extras(info, None))}]}
    (capture / "sysext-db.xml").write_bytes(plistlib.dumps(db))
    boot = "00000000-0000-4000-8000-000000000002"
    lines = [boot, "CDHash=" + old_hash]
    paths = {bake.ROOT: 0o755, bake.ROOT + "/.staging": 0o700, bake.ROOT + "/db.plist": 0o644,
             bake.ROOT + "/" + old_id: 0o755, old_path: 0o755, old_path + "/Contents": 0o755,
             old_path + "/Contents/MacOS": 0o755, old_path + "/Contents/Info.plist": 0o644,
             old_path + "/Contents/MacOS/" + bake.EXT: 0o755}
    for path, mode in paths.items():
        lines.append(f"{path} | size=1 mode={mode:o} uid=0 gid=0 mtime=1")
    for path in ("Contents/Info.plist", "Contents/MacOS/" + bake.EXT):
        lines.append("0" * 64 + "  " + old_path + "/" + path)
    lines.append("staged tree capture complete")
    (capture / "sysext-staged-tree.txt").write_text("\n".join(lines))
    for name, text in [("sysext-changed-files.txt", "post-approval changes capture complete"),
                       ("sysext-marker.txt", "sysext marker ready"), ("sysext-before.txt", "SystemExtensions")]:
        (capture / name).write_text((boot + "\n" if name != "sysext-before.txt" else "") + text)
    record = {"executables": [{"identifier": bake.EXT, "team": None, "arch": "arm64", "cdhash": "b" * 40,
                              "sha256": bake.digest((bundle / "Contents/MacOS" / bake.EXT).read_bytes())},
                             {"identifier": bake.HOST, "team": None, "arch": "arm64", "cdhash": "c" * 40}]}
    return capture, package, db, record


def adhoc_test(root):
    capture, package, db, record = adhoc_fixture(root)
    prepared = bake.prepare(capture, package, record)
    e = plistlib.loads(prepared["tree"][bake.ROOT + "/db.plist"][0])["extensions"][0]
    assert e["stagedCdhash"] == record["executables"][0]["cdhash"]
    assert list(e["stagedCdhashes"]) == [e["stagedCdhash"]]
    assert e["teamID"] == "!none" and e["references"][0]["teamID"] == "!none"   # also from a capture of our own older seed
    bad = copy.deepcopy(db)
    bad["extensions"][0]["teamID"] = "OTHERTEAM1"
    (capture / "sysext-db.xml").write_bytes(plistlib.dumps(bad))
    try:
        bake.prepare(capture, package, record)
    except SystemExit:
        pass
    else:
        raise AssertionError("accepted a team ID on an ad-hoc package")
    print("PASS synthetic ad-hoc clone: no Team ID, Mach service without team prefix, staged CDHash, refusals")


def fake_signed_macho(ident, payload, team=None):
    """Construct a minimal thin arm64 Mach-O carrying a real SHA-256 CodeDirectory (v0x20400)."""
    ident_b = ident.encode('ascii') + b'\0'
    team_b = (team.encode('ascii') + b'\0') if team else b''
    header_len = 88
    ident_off = header_len
    team_off = header_len + len(ident_b) if team else 0
    hashes_off = header_len + len(ident_b) + len(team_b)
    code_bytes = payload.ljust(64, b'\0')
    code_hash = bake.hashlib.sha256(code_bytes).digest()
    cd = struct.pack(
        '>9I4B4I4Q',
        0xfade0c02,
        hashes_off + 32,
        0x20400,
        0x0002 if not team else 0,
        hashes_off,
        ident_off,
        0,
        1,
        len(code_bytes),
        32,
        2,
        0,
        12,
        0,
        0,
        team_off,
        0,
        0,
        0,
        0,
        0,
    ) + ident_b + team_b + code_hash
    superblob = struct.pack('>3I2I', 0xfade0cc0, 20 + len(cd), 1, 0, 20) + cd
    # Mach-O 64 header (32 bytes) + LC_CODE_SIGNATURE (16 bytes) + payload + superblob.
    sig_off = 48 + len(code_bytes)
    macho = (
        struct.pack('<7I4x', 0xfeedfacf, 16777228, 0, 2, 1, 16, 0)
        + struct.pack('<4I', 0x1d, 16, sig_off, len(superblob))
        + code_bytes
        + superblob
    )
    return macho, bake.hashlib.sha256(cd).digest()[:20].hex()


def synthesize_test(root):
    for label, team in (('adhoc', None), ('team', bake.team_id())):
        pkg = root / f'synth-{label}'
        host_bin = pkg / 'PianoCamera.app/Contents/MacOS/PianoCamera'
        bundle = pkg / bake.ORIGIN.removeprefix('/Applications/')
        ext_bin = bundle / 'Contents/MacOS' / bake.EXT
        host_bin.parent.mkdir(parents=True)
        ext_bin.parent.mkdir(parents=True)
        host_bytes, host_cdhash = fake_signed_macho(bake.HOST, b'host-' + label.encode(), team)
        ext_bytes, ext_cdhash = fake_signed_macho(bake.EXT, b'ext-' + label.encode(), team)
        host_bin.write_bytes(host_bytes)
        ext_bin.write_bytes(ext_bytes)
        service = (f'{team}.' if team else '') + bake.EXT + '.service'
        info = {
            'CFBundleExecutable': bake.EXT,
            'CFBundleShortVersionString': '1.1',
            'CFBundleVersion': '5',
            'CMIOExtension': {'CMIOExtensionMachServiceName': service},
        }
        (bundle / 'Contents/Info.plist').write_bytes(plistlib.dumps(info))
        assert bake.macho_signature(ext_bytes) == (ext_cdhash, team)
        assert bake.macho_signature(host_bytes) == (host_cdhash, team)
        record = {
            'executables': [
                {'identifier': bake.EXT, 'team': team, 'arch': 'arm64', 'cdhash': ext_cdhash, 'sha256': bake.digest(ext_bytes)},
                {'identifier': bake.HOST, 'team': team, 'arch': 'arm64', 'cdhash': host_cdhash},
            ]
        }
        boot = '00000000-0000-0000-0000-000000000000'
        synth = bake.synthesize(pkg, record, boot_uuid=boot)
        db = plistlib.loads(synth['tree'][bake.ROOT + '/db.plist'][0])
        assert db['bootUUID'] == boot and db['version'] == 1 and db['developerMode'] is False
        entry = db['extensions'][0]
        assert entry['state'] == 'activated_enabled'
        assert entry['teamID'] == (team or '!none') and entry['references'][0]['teamID'] == (team or '!none')
        assert entry['stagedCdhash'] == ext_cdhash and list(entry['stagedCdhashes']) == [ext_cdhash]
        assert bake.unarchive(entry['additionalLaunchdPlistEntries']) == bake.expected_extras(info, team)
        mount = root / f'synth-seed-{label}'
        bake.seed(mount, synth)
        assert (mount / bake.ROOT.lstrip('/') / '.staging').stat().st_mode & 0o777 == 0o700
        staged_exec = mount / synth['record']['staged_path'].lstrip('/') / 'Contents/MacOS' / bake.EXT
        assert staged_exec.read_bytes() == ext_bytes and staged_exec.stat().st_mode & 0o777 == 0o755
    # Mismatched signer between host app and extension is refused.
    bad_pkg = root / 'synth-mismatch'
    (bad_pkg / 'PianoCamera.app/Contents/MacOS').mkdir(parents=True)
    bad_bundle = bad_pkg / bake.ORIGIN.removeprefix('/Applications/')
    (bad_bundle / 'Contents/MacOS').mkdir(parents=True)
    (bad_pkg / 'PianoCamera.app/Contents/MacOS/PianoCamera').write_bytes(fake_signed_macho(bake.HOST, b'h', None)[0])
    (bad_bundle / 'Contents/MacOS' / bake.EXT).write_bytes(fake_signed_macho(bake.EXT, b'e', bake.team_id())[0])
    (bad_bundle / 'Contents/Info.plist').write_bytes(plistlib.dumps({
        'CFBundleShortVersionString': '1.1', 'CFBundleVersion': '1',
        'CMIOExtension': {'CMIOExtensionMachServiceName': bake.EXT + '.service'}}))
    try:
        bake.synthesize(bad_pkg)
    except SystemExit:
        pass
    else:
        raise AssertionError('accepted mismatched host/extension Team IDs')
    print('PASS capture-free synthesize: Mach-O CodeDirectory CDHash/Team parsing, ad-hoc + team db.plist, and seed modes')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--capture', type=Path)
    p.add_argument('--package', type=Path)
    p.add_argument('--record', type=Path)
    a = p.parse_args()
    if a.capture or a.package:
        if not (a.capture and a.package and a.record):
            p.error('--capture, --package and --record are required together')
        package_spec = importlib.util.spec_from_file_location('package', HERE / 'package-camera.py')
        package_module = importlib.util.module_from_spec(package_spec)
        package_spec.loader.exec_module(package_module)
        package_record = package_module.package_record(a.package)
        assert package_record == json.loads((a.package / 'cdhashes.json').read_text())
        prepared = bake.prepare(a.capture, a.package, package_record)
        a.record.write_text(json.dumps(prepared['record'], indent=2) + '\n')
        print('PASS genuine capture: every preserved field and every derived field checked')
        return
    if bake.configured_team() is None:
        os.environ['PIANO_CAMERA_TEAM'] = 'TESTTEAM12'
    with tempfile.TemporaryDirectory() as temp:
        root = Path(temp)
        capture, package, db, record = fixture(root)
        prepared = bake.prepare(capture, package, record)
        output = plistlib.loads(prepared['tree'][bake.ROOT + '/db.plist'][0])
        e = output['extensions'][0]
        assert output['bootUUID'] == db['bootUUID']
        assert e['stagedCdhash'] == record['executables'][0]['cdhash']
        assert list(e['stagedCdhashes']) == [e['stagedCdhash']]
        assert e['references'][0]['appRef'] == 'file://' + bake.APP + '/'
        assert e['bundleVersion']['CFBundleVersion'] == '4'
        assert bake.prepare(capture, package, record)['tree'] == prepared['tree']
        changed_record = copy.deepcopy(record)
        changed_record['executables'][0]['cdhash'] = 'd' * 40
        changed = bake.prepare(capture, package, changed_record)
        assert changed['record']['staged_path'] != prepared['record']['staged_path']
        assert changed['record']['staged_cdhash'] == 'd' * 40
        mount = root / 'seed'
        bake.seed(mount, prepared)
        assert (mount / bake.ROOT.lstrip('/') / 'db.plist').read_bytes() == prepared['tree'][bake.ROOT + '/db.plist'][0]
        for path, (data, mode) in prepared['tree'].items():
            dest = mount / path.lstrip('/')
            assert dest.read_bytes() == data and dest.stat().st_mode & 0o777 == mode
        try:
            bake.seed(mount, prepared)
        except SystemExit:
            pass
        else:
            raise AssertionError('seed database overwrite accepted')
        blocked = root / 'blocked-seed' / bake.ROOT.lstrip('/')
        blocked.mkdir(parents=True)
        (blocked / '.staging').symlink_to(root / 'missing-staging')
        try:
            bake.seed(root / 'blocked-seed', prepared)
        except SystemExit:
            assert not (blocked / 'db.plist').exists()
            assert {path.name for path in blocked.iterdir()} == {'.staging'}
        else:
            raise AssertionError('symlink in seed accepted')
        for label, mutate in [
            ('non-record extension', lambda d: d.update(extensions=[17])),
            ('unknown header', lambda d: d.update(checksum='unexpected')),
            ('wrong version', lambda d: d.update(version=2)),
            ('developer mode', lambda d: d.update(developerMode=True)),
            ('unknown entry', lambda d: d['extensions'][0].update(surprise=1)),
            ('disabled', lambda d: d['extensions'][0].update(state='activated_disabled')),
            ('wrong team', lambda d: d['extensions'][0].update(teamID='OTHERTEAM')),
            ('hash disagreement', lambda d: d['extensions'][0].update(stagedCdhash='f' * 40)),
            ('incomplete hash', lambda d: d['extensions'][0].pop('stagedCdhashes') or d['extensions'][0].pop('stagedCdhash')),
            ('stale staged URL', lambda d: d['extensions'][0].update(stagedBundleURL='file:///wrong/')),
            ('wrong archive', lambda d: d['extensions'][0].update(additionalLaunchdPlistEntries=archive({'MachServices': {}}))),
            ('malformed keyed archive', lambda d: d['extensions'][0].update(additionalLaunchdPlistEntries=
                plistlib.dumps({'$archiver': 'NSKeyedArchiver', '$version': 100000}))),
            ('invalid reference shape', lambda d: d['extensions'][0].update(references=[17])),
            ('invalid staged UUID', lambda d: d['extensions'][0].update(uniqueID='invalid')),
        ]:
            bad = copy.deepcopy(db)
            mutate(bad)
            if label == 'incomplete hash':
                bad['extensions'][0].pop('stagedCdhash', None)
            (capture / 'sysext-db.xml').write_bytes(plistlib.dumps(bad))
            try:
                bake.prepare(capture, package, record)
            except SystemExit:
                pass
            else:
                raise AssertionError('accepted ' + label)
        print('PASS synthetic clone: sign/version rebasing, unchanged fields, deterministic output, modes, and malformed input refusals')
        adhoc_test(root / 'adhoc')
        synthesize_test(root / 'synth')


if __name__ == '__main__':
    main()
