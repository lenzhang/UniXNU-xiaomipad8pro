#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The W-176 class gate: the cover trackpad's multitouch device binds TopCase's trackpad class, never the bare V2 driver.

On 27.3 (26C5035r) AppleMultitouchHIDEventDriverV2::handleInterruptReport accepts only its fixed report-ID table (0x28, 0x29,
0x31, 0x43-0x45, 0x50, 0x5A, 0x60, 0x73-0x76) and drops report 0x02, the frame report of MtHid.h's mtFrame; the subclass
AppleMultitouchTrackpadHIDEventDriver (bundle com.apple.driver.AppleTopCaseHIDEventDriver) strips the 8-byte 0x02 header,
takes the embedded 0x31 from byte 8 and hands that to V2 (private REA-stuck-W-176-1224.md sections 1.2-1.3; the same
binding W-174 measured on the touch screen's device: touch-mt2d). The collection's own product-641 personalities name
the subclass; ours were the only direct V2 users.

    check-cover-trackpad-class.py [REPO]     default: this checkout; every rule below must hold
    check-cover-trackpad-class.py --self-test

- tooling/k27/kext/PianoKeyboard.json "PianoCoverMultitouch": CFBundleIdentifier com.apple.driver.AppleTopCaseHIDEventDriver,
  IOClass AppleMultitouchTrackpadHIDEventDriver, IOProviderClass IOHIDInterface, VendorID/ProductID = MtHid.h's kMtVendorId /
  kMtProductId, DeviceUsagePairs exactly [{1, 2}], LocationID = Wn8030Piano.h kMtCoverLocationId ('PKM'), IOProbeScore above
  5000 (the score the V2 binding had), and its owner kept: a root of tooling/kc/kc-keep.txt (kc_layout.py's keep roots) or a
  library of PianoKeyboard.json - a personality whose owner is not in the collection never binds, silently;
- no other personality of ours (any tooling/k27/kext/*.json) takes the cover device from it: one that could match the device
  (IOProviderClass IOHIDInterface and every identity key it names agrees: VendorID, ProductID / ProductIDArray, LocationID,
  DeviceUsagePairs, PrimaryUsagePage / PrimaryUsage, Transport, VersionNumber; keys it leaves out match anything) is refused
  when its IOProbeScore is the cover's or higher, or when it names another IOMatchCategory (it would attach beside).
Only hazards on the cover device are refused: V2 personalities for other devices, or lower-scored ones on this device, pass.
"""
import json
import re
import sys
import tempfile
from pathlib import Path

OWNER = 'com.apple.driver.AppleTopCaseHIDEventDriver'
CLASS = 'AppleMultitouchTrackpadHIDEventDriver'
V2 = 'AppleMultitouchHIDEventDriverV2'
OLD_SCORE = 5000
LOCATION = re.compile(r'constexpr\s+uint32_t\s+kMtCoverLocationId\s*=\s*(0x[0-9a-fA-F]+)\s*;')
IDENTITY = re.compile(r'kMtVendorId\s*=\s*(0x[0-9a-fA-F]+)\s*,\s*kMtProductId\s*=\s*(0x[0-9a-fA-F]+)\s*,\s*kMtVersion\s*=\s*(0x[0-9a-fA-F]+)')


class Refused(Exception):
    pass


def cover_device(repo):
    """The identity PianoKeyboardMT publishes (PianoKeyboard.cpp: MtHid.h's vendor/product/version, 'PKM', I2C, usage 1/2)."""
    found = LOCATION.findall((repo / 'package/PianoKeyboard/Wn8030Piano.h').read_text())
    if len(found) != 1:
        raise Refused('Wn8030Piano.h: kMtCoverLocationId is not defined exactly once')
    ident = IDENTITY.findall((repo / 'package/PianoTouch/MtHid.h').read_text())
    if len(ident) != 1:
        raise Refused('MtHid.h: kMtVendorId / kMtProductId / kMtVersion are not defined exactly once')
    vendor, product, version = (int(v, 16) for v in ident[0])
    return {'VendorID': vendor, 'ProductID': product, 'VersionNumber': version, 'LocationID': int(found[0], 16),
            'Transport': 'I2C', 'PrimaryUsagePage': 1, 'PrimaryUsage': 2}


def could_match(personality, device):
    """IOHIDInterface matching on the keys a personality names (a key left out matches anything)."""
    if personality.get('IOProviderClass') != 'IOHIDInterface':
        return False
    for key in ('VendorID', 'ProductID', 'LocationID', 'Transport', 'PrimaryUsagePage', 'PrimaryUsage', 'VersionNumber'):
        if key in personality and personality[key] != device[key]:
            return False
    if 'ProductIDArray' in personality and device['ProductID'] not in personality['ProductIDArray']:
        return False
    if 'DeviceUsagePairs' in personality:
        pairs = personality['DeviceUsagePairs']
        if not any(pair.get('DeviceUsagePage', device['PrimaryUsagePage']) == device['PrimaryUsagePage'] and
                   pair.get('DeviceUsage', device['PrimaryUsage']) == device['PrimaryUsage'] for pair in pairs):
            return False
    return True


def check(repo):
    repo = Path(repo)
    device = cover_device(repo)
    keep = set((repo / 'tooling/kc/kc-keep.txt').read_text().split())
    specs = {p.name: json.loads(p.read_text()) for p in sorted((repo / 'tooling/k27/kext').glob('*.json'))}
    if 'PianoKeyboard.json' not in specs:
        raise Refused('tooling/k27/kext/PianoKeyboard.json is missing')
    keyboard = specs['PianoKeyboard.json']
    cover = keyboard.get('personalities', {}).get('PianoCoverMultitouch')
    if not isinstance(cover, dict):
        raise Refused('PianoKeyboard.json: no PianoCoverMultitouch personality')
    want = {'CFBundleIdentifier': OWNER, 'IOClass': CLASS, 'IOProviderClass': 'IOHIDInterface', 'VendorID': device['VendorID'],
            'ProductID': device['ProductID'], 'LocationID': device['LocationID'],
            'DeviceUsagePairs': [{'DeviceUsagePage': 1, 'DeviceUsage': 2}]}
    for key, value in want.items():
        if cover.get(key) != value:
            raise Refused(f'PianoCoverMultitouch: {key} is {cover.get(key)!r}, not {value!r}')
    score = cover.get('IOProbeScore')
    if not isinstance(score, int) or score <= OLD_SCORE:
        raise Refused(f'PianoCoverMultitouch: IOProbeScore {score!r} is not above {OLD_SCORE}')
    if OWNER not in keep and OWNER not in keyboard.get('libraries', {}):
        raise Refused(f'PianoCoverMultitouch: its owner {OWNER} is kept neither by kc-keep.txt nor by PianoKeyboard.json')
    category = cover.get('IOMatchCategory')
    for name, spec in specs.items():
        for pname, personality in spec.get('personalities', {}).items():
            if personality is cover or not could_match(personality, device):
                continue
            other = personality.get('IOProbeScore', 0)
            if not isinstance(other, int) or other >= score:
                raise Refused(f'{name}: personality {pname!r} ({personality.get("IOClass")}, score {other!r}) matches the cover '
                              f'multitouch device and would win over PianoCoverMultitouch (score {score})')
            if personality.get('IOMatchCategory', category) != category:
                raise Refused(f'{name}: personality {pname!r} matches the cover multitouch device in another IOMatchCategory '
                              f'({personality.get("IOMatchCategory")!r}): it would attach beside PianoCoverMultitouch')
    return score


def self_test():
    """The rules on a scratch copy: the shipped shape passes, each broken one is refused."""
    good_cover = {'CFBundleIdentifier': OWNER, 'IOClass': CLASS, 'IOProviderClass': 'IOHIDInterface', 'VendorID': 1452,
                  'ProductID': 641, 'LocationID': 0x504b4d00, 'IOProbeScore': 6000,
                  'DeviceUsagePairs': [{'DeviceUsagePage': 1, 'DeviceUsage': 2}]}
    keyboard = {'libraries': {'com.apple.iokit.IOHIDFamily': '2.0.0'},
                'personalities': {'PianoKeyboardHIDEventDriver': {'CFBundleIdentifier': 'com.apple.iokit.IOHIDFamily',
                                                                  'IOClass': 'IOHIDEventDriver'},
                                  'PianoCoverMultitouch': good_cover}}
    v2 = dict(good_cover, CFBundleIdentifier='com.apple.driver.AppleMultitouchDriver', IOClass=V2, IOProbeScore=5000)
    # (personalities added to PianoKeyboard.json, kc-keep.txt text or None, another descriptor or None)
    passes = {
        'the shipped shape': (None, None, None),
        'a V2 personality of ours on another device (location PTM)': ({'Other': dict(v2, LocationID=0x50544d00)}, None, None),
        'a V2 personality in another descriptor, another product': (None, None, {'personalities': {'X': dict(v2, ProductID=642)}}),
        'a second personality on the cover device that loses (score 5000)': ({'PianoCoverMultitouchOld': v2}, None, None),
        'a higher-score personality on another usage pair': ({'Kbd': dict(v2, IOProbeScore=9000, DeviceUsagePairs=[
            {'DeviceUsagePage': 1, 'DeviceUsage': 6}])}, None, None),
        'a higher-score personality on another provider class': ({'Svc': dict(v2, IOProbeScore=9000, IOProviderClass='IOService')},
                                                                None, None),
    }
    refusals = {
        'the old V2 binding': ({'PianoCoverMultitouch': v2}, None, None),
        'the owner left as AppleMultitouchDriver': ({'PianoCoverMultitouch': dict(good_cover, CFBundleIdentifier='com.apple.driver.AppleMultitouchDriver')}, None, None),
        'the score kept at 5000': ({'PianoCoverMultitouch': dict(good_cover, IOProbeScore=5000)}, None, None),
        'another location': ({'PianoCoverMultitouch': dict(good_cover, LocationID=0x50544d00)}, None, None),
        'the owner not kept': (None, 'com.apple.driver.AppleMultitouchDriver\n', None),
        'a V2 personality on the cover device that wins (score 7000)': ({'PianoCoverMultitouchV2': dict(v2, IOProbeScore=7000)}, None, None),
        'a tie on the cover device (score 6000)': ({'Tie': dict(v2, IOProbeScore=6000)}, None, None),
        'a winning wildcard in another descriptor (no LocationID)': (None, None, {'personalities': {'X': {
            k: v for k, v in dict(v2, IOProbeScore=8000).items() if k != 'LocationID'}}}),
        'a lower score on the cover device in another IOMatchCategory': ({'Beside': dict(v2, IOProbeScore=100, IOMatchCategory='X')},
                                                                         None, None),
        'a winning ProductIDArray match': ({'Arr': {k: v for k, v in dict(v2, IOProbeScore=8000, ProductIDArray=[2, 641]).items()
                                                   if k != 'ProductID'}}, None, None),
    }
    with tempfile.TemporaryDirectory() as tmp:
        def repo(name, personalities=None, keep_text=None, other=None):
            root = Path(tmp, name)
            (root / 'package/PianoKeyboard').mkdir(parents=True)
            (root / 'package/PianoTouch').mkdir(parents=True)
            (root / 'tooling/k27/kext').mkdir(parents=True)
            (root / 'tooling/kc').mkdir(parents=True)
            (root / 'package/PianoKeyboard/Wn8030Piano.h').write_text('constexpr uint32_t kMtCoverLocationId = 0x504b4d00;   // PKM\n')
            (root / 'package/PianoTouch/MtHid.h').write_text('constexpr uint32_t kMtVendorId = 0x05ac, kMtProductId = 0x0281, kMtVersion = 0x0804;\n')
            (root / 'tooling/kc/kc-keep.txt').write_text(keep_text if keep_text is not None else
                                                         'com.apple.driver.AppleMultitouchDriver\n' + OWNER + '\n')
            spec = json.loads(json.dumps(keyboard))
            spec['personalities'].update(personalities or {})
            (root / 'tooling/k27/kext/PianoKeyboard.json').write_text(json.dumps(spec))
            if other is not None:
                (root / 'tooling/k27/kext/Other.json').write_text(json.dumps(other))
            return root
        for index, (label, (personalities, keep_text, other)) in enumerate(passes.items()):
            try:
                check(repo(f'good{index}', personalities, keep_text, other))
            except Refused as error:
                raise SystemExit(f'self-test: {label} was refused: {error}')
        for index, (label, (personalities, keep_text, other)) in enumerate(refusals.items()):
            try:
                check(repo(f'bad{index}', personalities, keep_text, other))
            except Refused:
                continue
            raise SystemExit(f'self-test: {label} was not refused')
    print(f'check-cover-trackpad-class self-test: {len(passes)} pass, {len(refusals)} refused')


def main(argv):
    if argv[1:] == ['--self-test']:
        self_test()
        return 0
    repo = Path(argv[1]) if len(argv) > 1 else Path(__file__).resolve().parents[2]
    try:
        score = check(repo)
    except Refused as error:
        print(f'check-cover-trackpad-class: REFUSED: {error}', file=sys.stderr)
        return 1
    print(f'check-cover-trackpad-class: PianoCoverMultitouch -> {OWNER} {CLASS} (score {score}), owner kept, nothing of ours takes the device from it')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
