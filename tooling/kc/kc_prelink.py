# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Build the XML metadata read by XNU's fileset loader."""

import copy
import hashlib
import json
import plistlib
import uuid

import kc_emit
from kc_native import SEGMENTS, signed

# XNU's kOSKextCodelessKextLoadAddr: the address of a bundle that has personalities but no executable.
SENTINEL = (1 << 63) - 1
EXECUTABLE_ADDRESSES = ('_PrelinkExecutableLoadAddr', '_PrelinkExecutableSourceAddr')


def normalize_codeless(info, filesets):
    """Give the personality-only bundles of a stock collection the form rebuild() keeps: no executable address.

    They carry the matching rules of accessories (Magic Trackpad, Mouse and Keyboard in AppleTopCaseDriverV2, the exceptions of
    USB disks) for drivers in other bundles. Returns the names of the bundles changed."""
    changed = []
    for row in info['_PrelinkInfoDictionary']:
        if row['CFBundleIdentifier'] not in filesets and row.get(EXECUTABLE_ADDRESSES[0]) == SENTINEL:
            for address in EXECUTABLE_ADDRESSES:
                row.pop(address, None)
            changed.append(row['CFBundleIdentifier'])
    return changed


def xml_bytes(info):
    return plistlib.dumps(info, fmt=plistlib.FMT_XML) + b'\0'


# native_uuid from yzddmr6/onepluspad-2pro-macos, BSD-2-Clause-Patent. See NOTICE-full-log-1227.md.
def native_uuid(bundle, segs, sites):
    # Unified logging looks up format strings by image UUID and offset. Include section
    # placement even when the strings match. Exclude the UUID itself and shared LINKEDIT.
    digest = hashlib.sha256(kc_emit.native_header(segs, bytes(16), 0, 0))
    for name in SEGMENTS:
        digest.update(segs[name]['data'])
    # Pointer targets live outside the segment bytes until chains are encoded.
    digest.update(json.dumps(sites, separators=(',', ':')).encode())
    return uuid.uuid5(uuid.NAMESPACE_URL, f'{bundle}:{digest.hexdigest()}').bytes


def descriptor_metadata(spec, segments=None, image_uuid=None):
    name, identifier = spec['name'], spec['bundle']
    version = spec.get('version', '1.0.0')
    metadata = {
        'CFBundleIdentifier': identifier,
        'CFBundleName': name,
        'CFBundleVersion': version,
        'CFBundleShortVersionString': version,
        'CFBundlePackageType': 'KEXT',
        'CFBundleInfoDictionaryVersion': '6.0',
        'OSBundleRequired': 'Root',
        'OSBundleLibraries': spec['libraries'],
        'IOKitPersonalities': spec['personalities'],
        '_PrelinkBundlePath': f'/System/Library/Extensions/{name}.kext',
    }
    if segments is not None:
        text = segments['__TEXT']
        metadata.update({
            'CFBundleExecutable': name,
            'OSBundleCompatibleVersion': '1.0.0',
            'OSBundleUUID': image_uuid,
            '_PrelinkExecutableRelativePath': f'Contents/MacOS/{name}',
            '_PrelinkExecutableLoadAddr': signed(text['va'], 64),
            '_PrelinkExecutableSourceAddr': signed(text['va'], 64),
            '_PrelinkExecutableSize': len(text['data']),
            '_PrelinkKmodInfo': signed(segments['__DATA']['va'], 64),
        })
    return metadata


def with_apple_values(spec, original):
    """SPEC with the values its personalities take from an entry of Apple's own driver ("apple_values": personality -> bundle, personality,
    keys), top level and DefaultMultitouchProperties alike. They come from the macOS being linked and are in none of our files; an entry or
    a key this macOS does not have leaves the personality as it is."""
    wanted = spec.get('apple_values')
    if not wanted:
        return spec
    spec = dict(spec, personalities=copy.deepcopy(spec['personalities']))
    for name, source in wanted.items():
        entry = next((row.get('IOKitPersonalities', {}).get(source['personality'], {}) for row in original
                      if row['CFBundleIdentifier'] == source['bundle']), {})
        ours = spec['personalities'][name]
        for mine, theirs in ((ours, entry), (ours.get('DefaultMultitouchProperties'), entry.get('DefaultMultitouchProperties', {}))):
            if mine is not None:
                mine.update({key: theirs[key] for key in source['keys'] if key in theirs})
    return spec


def rebuild(info, keep, stand_ins, linked, codeless, shift):
    original = info['_PrelinkInfoDictionary']
    linked = [(with_apple_values(spec, original), *rest) for spec, *rest in linked]
    codeless = [with_apple_values(spec, original) for spec in codeless]
    resources = {row['CFBundleIdentifier'] for row in original if row.get('OSKernelResource')}
    patches = {}
    for spec in [*(spec for spec, _, _ in linked), *codeless]:
        for name, personalities in spec.get('patch_personalities', {}).items():
            patches.setdefault(name, []).append(personalities)
    retained = []
    for row in original:
        identifier = row['CFBundleIdentifier']
        for patch in patches.get(identifier, ()):
            for personality, values in patch.items():
                row['IOKitPersonalities'][personality].update(values)
        if identifier in keep:
            for address in (*EXECUTABLE_ADDRESSES, '_PrelinkKmodInfo'):
                if address in row:
                    row[address] += shift
            libraries = row.get('OSBundleLibraries', {})
            for old in tuple(libraries):
                if old in stand_ins:
                    del libraries[old]
                    spec = stand_ins[old]
                    libraries[spec['bundle']] = spec.get('version', '1.0.0')
        elif identifier not in resources and (EXECUTABLE_ADDRESSES[0] in row or
                                               set(row.get('OSBundleLibraries', {})) - (keep | resources)):
            continue
        retained.append(row)
    retained.extend(descriptor_metadata(spec, segments, image_uuid) for spec, segments, image_uuid in linked)
    retained.extend(descriptor_metadata(spec) for spec in codeless)
    return xml_bytes(dict(info, _PrelinkInfoDictionary=retained))
