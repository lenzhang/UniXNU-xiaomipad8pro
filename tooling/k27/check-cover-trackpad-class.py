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
  IOClass AppleMultitouchTrackpadHIDEventDriver, IOProviderClass IOHIDInterface, VendorID 1452, ProductID 641, DeviceUsagePairs
  exactly [{1, 2}], LocationID = Wn8030Piano.h kMtCoverLocationId ('PKM'), IOProbeScore above 5000 (the score the V2 binding had);
- no personality of any tooling/k27/kext/*.json names IOClass AppleMultitouchHIDEventDriverV2 (replaced, not kept beside), and
  exactly one matches the cover device (vendor 1452, product 641, location 'PKM');
- every personality whose owner is a com.apple.* bundle names one the collection keeps: a library of its descriptor or a root of
  tooling/kc/kc-keep.txt (kc_layout.py's keep roots); a personality whose owner is not in the collection never binds, silently.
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


class Refused(Exception):
    pass


def cover_location(repo):
    found = LOCATION.findall((repo / 'package/PianoKeyboard/Wn8030Piano.h').read_text())
    if len(found) != 1:
        raise Refused('Wn8030Piano.h: kMtCoverLocationId is not defined exactly once')
    return int(found[0], 16)


def check(repo):
    repo = Path(repo)
    location = cover_location(repo)
    keep = set((repo / 'tooling/kc/kc-keep.txt').read_text().split())
    specs = {p.name: json.loads(p.read_text()) for p in sorted((repo / 'tooling/k27/kext').glob('*.json'))}
    if 'PianoKeyboard.json' not in specs:
        raise Refused('tooling/k27/kext/PianoKeyboard.json is missing')
    cover = specs['PianoKeyboard.json'].get('personalities', {}).get('PianoCoverMultitouch')
    if not isinstance(cover, dict):
        raise Refused('PianoKeyboard.json: no PianoCoverMultitouch personality')
    want = {'CFBundleIdentifier': OWNER, 'IOClass': CLASS, 'IOProviderClass': 'IOHIDInterface', 'VendorID': 1452,
            'ProductID': 641, 'LocationID': location, 'DeviceUsagePairs': [{'DeviceUsagePage': 1, 'DeviceUsage': 2}]}
    for key, value in want.items():
        if cover.get(key) != value:
            raise Refused(f'PianoCoverMultitouch: {key} is {cover.get(key)!r}, not {value!r}')
    score = cover.get('IOProbeScore')
    if not isinstance(score, int) or score <= OLD_SCORE:
        raise Refused(f'PianoCoverMultitouch: IOProbeScore {score!r} is not above {OLD_SCORE}')
    matches = 0
    for name, spec in specs.items():
        for pname, personality in spec.get('personalities', {}).items():
            if personality.get('IOClass') == V2:
                raise Refused(f'{name}: personality {pname!r} binds {V2} directly (it drops report 0x02)')
            if (personality.get('VendorID'), personality.get('ProductID'), personality.get('LocationID')) == (1452, 641, location):
                matches += 1
            owner = personality.get('CFBundleIdentifier', '')
            if owner.startswith('com.apple.') and owner not in spec.get('libraries', {}) and owner not in keep:
                raise Refused(f'{name}: personality {pname!r} is owned by {owner}, which neither its libraries nor kc-keep.txt keep')
    if matches != 1:
        raise Refused(f'{matches} personalities match the cover multitouch device (vendor 1452, product 641, location {location:#x})')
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
    cases = {
        'the old V2 binding': ({'PianoCoverMultitouch': v2}, None, None),
        'the owner left as AppleMultitouchDriver': ({'PianoCoverMultitouch': dict(good_cover, CFBundleIdentifier='com.apple.driver.AppleMultitouchDriver')}, None, None),
        'the score kept at 5000': ({'PianoCoverMultitouch': dict(good_cover, IOProbeScore=5000)}, None, None),
        'another location': ({'PianoCoverMultitouch': dict(good_cover, LocationID=0x50544d00)}, None, None),
        'the V2 binding kept beside': ({'PianoCoverMultitouchV2': dict(v2, LocationID=0x50544d01)}, None, None),
        'a second personality on the cover device': ({'PianoCoverMultitouchTwo': dict(good_cover)}, None, None),
        'the owner not kept': (None, 'com.apple.driver.AppleMultitouchDriver\n', None),
        'a V2 personality in another descriptor': (None, None, {'personalities': {'X': {'IOClass': V2}}}),
    }
    with tempfile.TemporaryDirectory() as tmp:
        def repo(name, personalities=None, keep_text=None, other=None):
            root = Path(tmp, name)
            (root / 'package/PianoKeyboard').mkdir(parents=True)
            (root / 'tooling/k27/kext').mkdir(parents=True)
            (root / 'tooling/kc').mkdir(parents=True)
            (root / 'package/PianoKeyboard/Wn8030Piano.h').write_text('constexpr uint32_t kMtCoverLocationId = 0x504b4d00;   // PKM\n')
            (root / 'tooling/kc/kc-keep.txt').write_text(keep_text if keep_text is not None else
                                                         'com.apple.driver.AppleMultitouchDriver\n' + OWNER + '\n')
            spec = json.loads(json.dumps(keyboard))
            spec['personalities'].update(personalities or {})
            (root / 'tooling/k27/kext/PianoKeyboard.json').write_text(json.dumps(spec))
            if other is not None:
                (root / 'tooling/k27/kext/Other.json').write_text(json.dumps(other))
            return root
        check(repo('good'))
        for index, (label, (personalities, keep_text, other)) in enumerate(cases.items()):
            try:
                check(repo(f'bad{index}', personalities, keep_text, other))
            except Refused:
                continue
            raise SystemExit(f'self-test: {label} was not refused')
    print(f'check-cover-trackpad-class self-test: 1 passes, {len(cases)} refused')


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
    print(f'check-cover-trackpad-class: PianoCoverMultitouch -> {OWNER} {CLASS} (score {score}), owner kept, no direct {V2}')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
