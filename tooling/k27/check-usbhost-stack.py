#!/usr/bin/env python3
"""Check the native USB host stack's nub client and boot-time resource gates (docs/drivers/usb-host.md).

    check-usbhost-stack.py KC.bin

Reads the linked collection's __PRELINK_INFO (kext names, libraries and personalities only). The stack's kexts are those only its
own bundles pull in (the closure of the stack bundle's and PianoXhciHost's libraries, minus every other bundle's). Refused:
  - no automatic client for the nub at all, or **more than one** (path A1's codeless AppleUSBXHCI personality and path A2's
    PianoXhciHost personality must never both be in one collection: two clients would compete for one nub);
  - a missing or ungated host resource personality, including those shared with Bluetooth;
  - another stack-only personality on IOResources that is not behind PianoUsbHostStack, unless it waits for a resource the stack
    itself publishes;
  - a stack personality on a provider that exists at boot (IOPlatformExpertDevice, IOPlatformDevice, IOService, AppleARMIODevice,
    IODTNub) without a name match (name-matched ones are listed: the ADT must not have such a node).
  - A2 without the SCSI block driver, the three kernel HID fallbacks scoped to the host nub, or USB audio with Apple's own
    AppleAudioClockLibs (a sound card would enumerate and stop there);
  - A2 with an accessory of ACCESSORIES that no kept kext takes (it would enumerate and stop there), or with a personality that
    names a bundle the collection lacks: IOCatalogue holds that match open, so the device stays busy and dead.
Exit 0 when the stack is gated, 1 otherwise. With none of the stack bundles in the collection: nothing to check (exit 0).

Path A2 (PianoXhciHost, docs/drivers/usb-host.md §5.4) differs in one way that is printed, not refused: our own subclass names
AppleUSBXHCI and IOUSBHostFamily as libraries, so those two kexts (and their own dependencies) are **loaded at boot** instead of
on demand. They still match nothing: the generic AppleUSBXHCI has no personality of its own, the family's boot personalities stay
behind the gate resource, and the subclass's only personality waits for PianoUsbHostNub, which exists while the port has a host session.
"""
import plistlib
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'kc'))
from fileset_kc import Kernelcache

GATE = 'PianoUsbHostStack'
# The bundles that carry the stack: path A1's codeless one, path A2's codeless one and A2's own subclass.
A2_STACK = 'com.unixnu.driver.PianoUsbHostStackA2'
BUNDLES = ('com.unixnu.driver.PianoUsbHostStack', A2_STACK, 'com.unixnu.driver.PianoXhciHost')
A2_BUNDLE = 'com.unixnu.driver.PianoXhciHost'
NUB = 'PianoUsbHostNub'
SCSI_BLOCK = 'com.apple.iokit.IOSCSIBlockCommandsDevice'
USB_AUDIO, AUDIO_CLOCK = 'com.apple.driver.AppleUSBAudio', 'com.apple.driver.AppleAudioClockLibs'
RESOURCE_GATES = (
    ('com.apple.iokit.IOUSBHostFamily', 'AppleUSBHostResources'),
    ('com.apple.iokit.IOUSBHostFamily', 'AppleUSBHostResourcesTypeC'),
    ('com.apple.iokit.IOUSBMassStorageDriver', 'IOUSBMassStorageResource'),
)
# Resources the stack's own kexts publish once loaded (so a personality waiting for one cannot match before the stack loads).
STACK_RESOURCES = {'com.apple.iokit.SCSISubsystemGlobals'}
# One nub per class of accessory, as its USB or HID descriptor gives it, and the driver that must take it. The rules of
# PianoUsbHostStackA2 for any USB keyboard or mouse claim the Magic accessories too, and must lose.
APPLE_USB, APPLE_BLUETOOTH = 0x05ac, 0x004c
CABLE = {'Transport': 'USB', 'below': NUB}
DEVICE, INTERFACE, HID, L2CAP = 'IOUSBHostDevice', 'IOUSBHostInterface', 'IOHIDInterface', 'IOBluetoothL2CAPChannel'
PATCHER, TOPCASE = 'com.apple.driver.usb.realtek8153patcher', 'com.apple.driver.AppleTopCaseHIDEventDriver'
USB_TOPCASE, MAGIC_KEYS = 'com.apple.driver.AppleUSBTopCaseDriver', 'com.apple.driver.AppleHIDKeyboard'
ACTUATOR, OLD_MAGIC = 'com.apple.driver.AppleActuatorDriver', 'com.apple.driver.AppleBluetoothMultitouch'
IPHONE, ACM = 'com.apple.driver.usb.AppleUSBHostiOSDevice', 'com.apple.driver.usb.cdc.acm'
NCM, ECM = 'com.apple.driver.usb.cdc.ncm', 'com.apple.driver.usb.cdc.ecm'
ACCESSORIES = (
    # A Realtek adapter starts in its vendor configuration; the patcher selects the one with CDC NCM.
    ('Realtek RTL8153 Ethernet', DEVICE, {'idVendor': 0x0bda, 'idProduct': 0x8153, 'bDeviceClass': 0}, PATCHER),
    ('Realtek RTL8156 Ethernet', DEVICE, {'idVendor': 0x0bda, 'idProduct': 0x8156, 'bDeviceClass': 0}, PATCHER),
    ('CDC NCM Ethernet', INTERFACE, {'bInterfaceClass': 2, 'bInterfaceSubClass': 13, 'bInterfaceProtocol': 0}, NCM),
    ('CDC ECM Ethernet', INTERFACE, {'bInterfaceClass': 2, 'bInterfaceSubClass': 6, 'bInterfaceProtocol': 0}, ECM),
    ('CDC ACM serial port', INTERFACE, {'bInterfaceClass': 2, 'bInterfaceSubClass': 2, 'bInterfaceProtocol': 1}, ACM),
    ('CDC ACM serial data', INTERFACE, {'bInterfaceClass': 10, 'bInterfaceSubClass': 0, 'bInterfaceProtocol': 0}, ACM),
    ('USB audio control', INTERFACE, {'bInterfaceClass': 1, 'bInterfaceSubClass': 1, 'bInterfaceProtocol': 0}, USB_AUDIO),
    ('USB audio stream', INTERFACE, {'bInterfaceClass': 1, 'bInterfaceSubClass': 2, 'bInterfaceProtocol': 0}, USB_AUDIO),
    ('iPhone', DEVICE, {'idVendor': APPLE_USB, 'idProduct': 0x12a8, 'bDeviceClass': 0}, IPHONE),
    ('Magic Trackpad, wired', INTERFACE, {'idVendor': APPLE_USB, 'idProduct': 0x0324, 'bConfigurationValue': 1,
     'bInterfaceNumber': 1, 'bInterfaceClass': 3, 'bInterfaceSubClass': 0, 'bInterfaceProtocol': 0, 'below': NUB}, USB_TOPCASE),
    ('Magic Trackpad touch, wired', HID, {'VendorID': APPLE_USB, 'ProductID': 0x0324, 'usage': (1, 2), **CABLE}, TOPCASE),
    ('Magic Trackpad click, wired', HID, {'VendorID': APPLE_USB, 'ProductID': 0x0324, 'usage': (0xff00, 13), **CABLE}, ACTUATOR),
    ('Magic Trackpad touch, Bluetooth', HID, {'VendorID': APPLE_BLUETOOTH, 'ProductID': 0x0324, 'usage': (1, 2)}, TOPCASE),
    ('Magic Trackpad click, Bluetooth', HID, {'VendorID': APPLE_BLUETOOTH, 'ProductID': 0x0324, 'usage': (0xff00, 13)}, ACTUATOR),
    ('Magic Mouse, Bluetooth', HID, {'VendorID': APPLE_BLUETOOTH, 'ProductID': 0x0323, 'usage': (1, 2)}, TOPCASE),
    ('Magic Mouse of 2009, Bluetooth', L2CAP, {'VendorID': APPLE_USB, 'ProductID': 0x030d, 'PSM': 17}, OLD_MAGIC),
    ('Magic Keyboard, wired', HID, {'VendorID': APPLE_USB, 'ProductID': 0x029a, 'usage': (1, 6), **CABLE}, MAGIC_KEYS),
    ('Magic Keyboard, Bluetooth', HID, {'VendorID': APPLE_BLUETOOTH, 'ProductID': 0x029a, 'usage': (1, 6)}, MAGIC_KEYS),
)
# Kernel modules without personalities, named by a system extension's.
ACCESSORY_MODULES = (('USB camera', 'com.apple.UVCService'),)
IDENTITY = ('idVendor', 'bDeviceClass', 'bConfigurationValue', 'bInterfaceNumber', 'bInterfaceClass', 'bInterfaceSubClass',
            'bInterfaceProtocol', 'VendorID', 'Transport', 'PSM')
BOOT_PROVIDERS = {'IOPlatformExpertDevice', 'IOPlatformDevice', 'IOService', 'AppleARMIODevice', 'IODTNub'}


def check_resource_gates(by_id):
    problems = []
    for bundle, name in RESOURCE_GATES:
        personalities = by_id.get(bundle, {}).get('IOKitPersonalities') or {}
        props = personalities.get(name, {})
        if props.get('IOProviderClass') != 'IOResources' or props.get('IOResourceMatch') != GATE:
            problems.append(f'{bundle} "{name}": expected IOResources gated on {GATE}')
    return problems


def check_a2_consumers(by_id):
    problems = []
    scsi = by_id.get(SCSI_BLOCK, {}).get('IOKitPersonalities') or {}
    if not any(p.get('IOClass') == 'IOSCSIPeripheralDeviceType00' and
               p.get('IOProviderClass') == 'IOSCSIPeripheralDeviceNub' for p in scsi.values()):
        problems.append('A2: no SCSI direct-access block personality on IOSCSIPeripheralDeviceNub')

    audio = by_id.get(USB_AUDIO, {})
    streams = {p.get('bInterfaceSubClass') for p in (audio.get('IOKitPersonalities') or {}).values()
               if p.get('IOProviderClass') == 'IOUSBHostInterface' and p.get('bInterfaceClass') == 1}
    if not {1, 2} <= streams:
        problems.append(f'A2: no {USB_AUDIO} personalities for the audio control and streaming interfaces')
    if AUDIO_CLOCK not in by_id or AUDIO_CLOCK not in audio.get('OSBundleLibraries', {}):
        problems.append(f'A2: {USB_AUDIO} is not linked against {AUDIO_CLOCK}')

    interfaces, event_driver = set(), False
    fallbacks = by_id[A2_STACK].get('IOKitPersonalities') or {}
    for name, p in fallbacks.items():
        if p.get('IOParentMatch') != {'IOProviderClass': NUB}:
            problems.append(f'A2: "{name}" must match only below {NUB}')
        if (p.get('CFBundleIdentifier') == 'com.apple.driver.usb.IOUSBHostHIDDevice' and
                p.get('IOClass') == 'IOUSBHostHIDDevice' and p.get('IOProviderClass') == 'IOUSBHostInterface' and
                p.get('bInterfaceClass') == 3 and p.get('HIDDefaultBehavior') == ''):
            interfaces.add(p.get('bInterfaceSubClass'))
            # AppleUserHIDDrivers.dext claims the same interfaces with 1. It writes to a security key's interrupt endpoint; the
            # kernel driver writes to endpoint 0, where the key does not answer.
            if p.get('IOProbeScore', 0) > 0:
                problems.append(f'A2: "{name}" comes before Apple\'s HID driver extension, whose probe score is 1')
        if (p.get('CFBundleIdentifier') == 'com.apple.iokit.IOHIDFamily' and p.get('IOClass') == 'IOHIDEventDriver' and
                p.get('IOProviderClass') == 'IOHIDInterface' and p.get('IOPropertyMatch') == {'Transport': 'USB'}):
            usages = {(u.get('DeviceUsagePage'), u.get('DeviceUsage')) for u in p.get('DeviceUsagePairs', [])}
            event_driver |= {(1, 2), (1, 6), (12, 1)} <= usages
    if interfaces != {0, 1} or not event_driver:
        problems.append('A2: missing USB HID interface or keyboard, mouse and consumer event fallback')
    return problems


def score(personality, provider, nub):
    """How strongly a personality claims a nub by its descriptor, or None when it does not.

    HID: IOProbeScore and what IOHIDFamily's MatchPropertyTable adds (IOHIDFamilyPrivate.cpp). USB: a rule that names the product
    or the vendor comes before one for a class, as Apple's TopCase rules do before our fallbacks (yzddmr6/onepluspad-2pro-macos
    #520)."""
    if personality.get('IOProviderClass') != provider or 'IONameMatch' in personality:
        return None
    if personality.get('IOParentMatch', {'IOProviderClass': nub.get('below')}) != {'IOProviderClass': nub.get('below')}:
        return None
    wanted = {key: personality[key] for key in IDENTITY if key in personality} | personality.get('IOPropertyMatch', {})
    if any(value not in ('*', nub.get(key)) for key, value in wanted.items()):
        return None
    product = 0
    for key in ('idProduct', 'ProductID'):
        named = [*personality.get(f'{key}Array', ()), *([personality[key]] if key in personality else [])]
        if '*' not in named and named:
            if nub.get(key, 0) & personality.get(f'{key}Mask', 0xffff) not in named:
                return None
            product = 1000 if key in personality else 975
    pairs = personality.get('DeviceUsagePairs')
    if pairs and nub.get('usage') not in {(pair.get('DeviceUsagePage'), pair.get('DeviceUsage')) for pair in pairs}:
        return None
    explicit = personality.get('IOProbeScore', 0)
    if provider == HID:
        return (explicit + (5000 + product if 'VendorID' in personality else 0) + (1000 if 'Transport' in personality else 0) +
                (1200 if pairs else 0),)
    return bool(product), 'idVendor' in personality, explicit


def check_accessories(by_id):
    rules = [(bundle, name, p) for bundle, row in by_id.items() for name, p in (row.get('IOKitPersonalities') or {}).items()]
    problems = [f'A2: {what}: {module} is not in the collection' for what, module in ACCESSORY_MODULES if module not in by_id]
    for what, provider, nub, driver in ACCESSORIES:
        claims = [(claim, p.get('CFBundleIdentifier')) for _, _, p in rules if (claim := score(p, provider, nub))]
        first = max((claim for claim, _ in claims), default=None)
        if driver not in by_id:
            problems.append(f'A2: {what}: {driver} is not in the collection')
        elif (first, driver) not in claims:
            problems.append(f'A2: {what}: no personality gives it to {driver}')
    absent = {}
    for bundle, name, p in rules:
        if p.get('CFBundleIdentifier', bundle) not in by_id:
            absent.setdefault((bundle, p['CFBundleIdentifier']), []).append(name)
    problems.extend(f'{bundle}: {len(names)} personalities ("{names[0]}") name {driver}, which is not in the collection'
                    for (bundle, driver), names in sorted(absent.items()))
    return problems


def read_prelink_info(kc):
    prelink = next(s for s in kc.segments if s['name'] == '__PRELINK_INFO')
    section = next(s for s in prelink['sections'] if s['name'] == '__info')
    start = section['fileoff']
    data = bytes(kc.data[start:start + section['size']])
    end = len(data.rstrip(b'\0'))
    if not data.startswith(b'bplist00'):
        return plistlib.loads(data[:end])['_PrelinkInfoDictionary']

    # A binary plist ends with the nonzero 64-bit offset table address. Up to
    # seven zero bytes can belong to that address before the section padding.
    for size in range(end, min(len(data), end + 7) + 1):
        try:
            return plistlib.loads(data[:size])['_PrelinkInfoDictionary']
        except plistlib.InvalidFileException:
            continue
    raise plistlib.InvalidFileException('invalid binary prelink metadata')


def main():
    kc = Kernelcache(Path(sys.argv[1]).read_bytes())
    info = read_prelink_info(kc)
    by_id = {e['CFBundleIdentifier']: e for e in info}
    ours = [b for b in BUNDLES if b in by_id]
    if not ours:
        print('usbhost stack: not in this collection (nothing to check)')
        return 0

    def closure(roots):
        seen, todo = set(), list(roots)
        while todo:
            name = todo.pop()
            if name in seen or name not in by_id:
                continue
            seen.add(name)
            todo.extend(by_id[name].get('OSBundleLibraries', {}))
        return seen

    # The accessory drivers are part of the stack. A bundle without an executable loads nothing, so it keeps nothing out of it.
    accessories = {driver for *_, driver in ACCESSORIES} | {module for _, module in ACCESSORY_MODULES}
    rules_only = {e['CFBundleIdentifier'] for e in info if not e.get('OSKernelResource') and '_PrelinkExecutableLoadAddr' not in e}
    ours += sorted(rules_only - set(ours))
    stack = closure([lib for b in ours for lib in by_id[b].get('OSBundleLibraries', {})] + sorted(accessories))
    others = closure([lib for e in info if e['CFBundleIdentifier'] not in ours and e['CFBundleIdentifier'] not in stack
                      for lib in e.get('OSBundleLibraries', {})] +
                     [e['CFBundleIdentifier'] for e in info if e['CFBundleIdentifier'] not in ours and e['CFBundleIdentifier'] not in stack])
    only = sorted(stack - others)
    problems, named = check_resource_gates(by_id), []
    if not problems:
        print('usbhost stack: all three host resource personalities gated, including Bluetooth dependencies')
    # Exactly one automatic client for the nub: A1's codeless AppleUSBXHCI personality, or A2's own PianoXhciHost one.
    clients = [f'{bundle} "{name}" ({p.get("IOClass")})' for bundle in by_id
               for name, p in (by_id[bundle].get('IOKitPersonalities') or {}).items() if p.get('IOProviderClass') == NUB]
    if not clients:
        problems.append(f'no personality on {NUB}: nothing would attach to the nub (A1\'s codeless AppleUSBXHCI or A2\'s PianoXhciHost)')
    elif len(clients) > 1:
        problems.append(f'{len(clients)} personalities on {NUB} ({"; ".join(clients)}): two automatic clients would compete for one nub')
    else:
        print(f'usbhost stack: the nub\'s only client is {clients[0]}')
    if A2_BUNDLE in by_id:
        print(f'usbhost stack: path A2: {A2_BUNDLE} links AppleUSBXHCI and IOUSBHostFamily, so those load at boot; they match '
              f'nothing without the gate resource {GATE} and the nub')
    if A2_STACK in by_id:
        consumer_problems = check_a2_consumers(by_id)
        problems.extend(consumer_problems)
        if not consumer_problems:
            print('usbhost stack: A2 SCSI direct-access block driver, USB audio and host-nub-scoped HID fallbacks present')
        accessory_problems = check_accessories(by_id)
        problems.extend(accessory_problems)
        if not accessory_problems:
            print(f'usbhost stack: a driver for each of {len(ACCESSORIES) + len(ACCESSORY_MODULES)} accessory interfaces, '
                  'and no personality without its bundle')
    gated = 0
    for name in only:
        for pname, p in (by_id[name].get('IOKitPersonalities') or {}).items():
            provider, resource = p.get('IOProviderClass'), p.get('IOResourceMatch')
            if resource == GATE:
                gated += 1
                continue
            if provider == 'IOResources':
                if resource in STACK_RESOURCES:
                    continue
                problems.append(f'{name} "{pname}": IOResources personality not behind {GATE} (IOResourceMatch {resource!r})')
            elif provider in BOOT_PROVIDERS:
                if p.get('IONameMatch') or p.get('IOPropertyMatch') or p.get('IOParentMatch'):
                    named.append(f'{name} "{pname}": {provider} {p.get("IONameMatch") or p.get("IOPropertyMatch") or p.get("IOParentMatch")}')
                else:
                    problems.append(f'{name} "{pname}": matches any {provider}')
    print(f'usbhost stack: {len(only)} stack-only kexts, {gated} gated personalities in those kexts')
    for line in named:
        print(f'  name-matched (the ADT must not have such a node): {line}')
    for line in problems:
        print(f'  NOT INERT: {line}')
    return 1 if problems else 0


if __name__ == '__main__':
    sys.exit(main())
