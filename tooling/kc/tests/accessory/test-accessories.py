#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""The accessory gate of the image build (check-usbhost-stack.py) on synthetic collections and descriptors. No Apple bytes."""

import copy
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from accessory_fixture import HID, TOOLS, stock_with

K27 = TOOLS.parent / 'k27'
IOKIT, FAMILY, STORAGE = 'com.apple.kpi.iokit', 'com.apple.iokit.IOUSBHostFamily', 'com.apple.iokit.IOUSBMassStorageDriver'
SCSI, AUDIO, CLOCK = 'com.apple.iokit.IOSCSIBlockCommandsDevice', 'com.apple.driver.AppleUSBAudio', 'com.apple.driver.AppleAudioClockLibs'
USB_HID, PATCHER = 'com.apple.driver.usb.IOUSBHostHIDDevice', 'com.apple.driver.usb.realtek8153patcher'
NCM, ECM, ACM = (f'com.apple.driver.usb.cdc.{name}' for name in ('ncm', 'ecm', 'acm'))
IPHONE, CAMERA = 'com.apple.driver.usb.AppleUSBHostiOSDevice', 'com.apple.UVCService'
USB_TOPCASE, TOPCASE = 'com.apple.driver.AppleUSBTopCaseDriver', 'com.apple.driver.AppleTopCaseHIDEventDriver'
KEYS, ACTUATOR = 'com.apple.driver.AppleHIDKeyboard', 'com.apple.driver.AppleActuatorDriver'
OLD_MAGIC, RULES = 'com.apple.driver.AppleBluetoothMultitouch', 'com.apple.driver.AppleTopCaseDriverV2'
COMPOSITE = 'com.apple.driver.usb.AppleUSBHostCompositeDevice'
ADDED = (IPHONE, ACM, PATCHER, USB_TOPCASE, KEYS, OLD_MAGIC, ACTUATOR, CAMERA)


def usb(driver, kind, **keys):
    return {'CFBundleIdentifier': driver, 'IOProviderClass': kind, **keys}


def hid(driver, vendor, products, page, usage):
    return {'CFBundleIdentifier': driver, 'IOProviderClass': 'IOHIDInterface', 'VendorID': vendor, 'ProductIDArray': products,
            'DeviceUsagePairs': [{'DeviceUsagePage': page, 'DeviceUsage': usage}]}


def collection():
    """Rows by bundle: (libraries, personalities). The rules of a Mac for these accessories, in the least form."""
    device, interface = 'IOUSBHostDevice', 'IOUSBHostInterface'
    gate = {'IOProviderClass': 'IOResources', 'IOResourceMatch': 'PianoUsbHostStack'}
    magic = {f'{vendor} {what}': hid(driver, vendor, products, page, usage) for vendor in (0x05ac, 0x004c)
             for what, driver, products, page, usage in (
                 ('trackpad', TOPCASE, [0x0265, 0x0324], 1, 2), ('mouse', TOPCASE, [0x0323], 1, 2),
                 ('click', ACTUATOR, [0x0265, 0x0324], 0xff00, 13), ('keyboard', KEYS, [0x029a], 1, 6))}
    magic['trackpad interface'] = usb(USB_TOPCASE, interface, idVendor=0x05ac, idProductArray=[0x0324], bInterfaceNumber='*',
                                      bConfigurationValue=1)
    cdc = {name: {'control': usb(name, interface, bInterfaceClass=2, bInterfaceSubClass=subclass, bInterfaceProtocol='*')}
           for name, subclass in ((NCM, 13), (ECM, 6), (ACM, 2))}
    cdc[ACM]['data'] = usb(ACM, interface, bInterfaceClass=10, bInterfaceSubClass=0)
    return {
        FAMILY: ((), {'AppleUSBHostResources': gate, 'AppleUSBHostResourcesTypeC': gate}),
        STORAGE: ((FAMILY,), {'IOUSBMassStorageResource': gate}),
        SCSI: ((), {'disk': {'IOClass': 'IOSCSIPeripheralDeviceType00', 'IOProviderClass': 'IOSCSIPeripheralDeviceNub'}}),
        CLOCK: ((), {}), USB_HID: ((FAMILY, HID), {}),
        COMPOSITE: ((FAMILY,), {'composite': usb(COMPOSITE, device, bDeviceClass=0)}),
        AUDIO: ((FAMILY, CLOCK), {str(i): usb(AUDIO, interface, bInterfaceClass=1, bInterfaceSubClass=i) for i in (1, 2)}),
        **{name: ((FAMILY,), rules) for name, rules in cdc.items()},
        PATCHER: ((FAMILY,), {'Realtek': usb(PATCHER, device, idVendor=0x0bda, idProductArray=[0x8153, 0x8156], IOProbeScore=11000)}),
        IPHONE: ((FAMILY,), {'iOS': usb(IPHONE, device, idVendor=0x05ac, idProductMask=0xfff0, idProductArray=[0x12a0],
                                        IOProbeScore=10000)}),
        CAMERA: ((FAMILY,), {}), USB_TOPCASE: ((FAMILY, KEYS), {}), KEYS: ((HID,), {}), ACTUATOR: ((HID,), {}), TOPCASE: ((HID,), {}),
        OLD_MAGIC: ((), {'mouse': {'CFBundleIdentifier': OLD_MAGIC, 'IOProviderClass': 'IOBluetoothL2CAPChannel',
                                   'VendorID': 0x05ac, 'ProductID': 0x030d, 'PSM': 17}}),
        RULES: ((HID,), magic),
    }


class AccessoryTests(unittest.TestCase):
    def check(self, bundles, fallback_score=None):
        rows = [{'CFBundleIdentifier': IOKIT, 'OSKernelResource': True}]
        for name, (libraries, personalities) in bundles.items():
            rows.append({'CFBundleIdentifier': name, 'OSBundleLibraries': dict.fromkeys((IOKIT, *libraries), '1.0'),
                         'IOKitPersonalities': personalities})
            if name != RULES:
                rows[-1]['_PrelinkExecutableLoadAddr'] = -(1 << 36)
        for name in ('PianoUsbHostStackA2', 'PianoXhciHost'):
            spec = json.loads((K27 / f'kext/{name}.json').read_text())
            if fallback_score is not None:
                for rule in spec['personalities'].values():
                    if rule.get('IOClass') == 'IOUSBHostHIDDevice':
                        rule['IOProbeScore'] = fallback_score
            rows.append({'CFBundleIdentifier': spec['bundle'], 'OSBundleLibraries': spec['libraries'],
                         'IOKitPersonalities': spec['personalities']})
            if 'objects' in spec:
                rows[-1]['_PrelinkExecutableLoadAddr'] = -(1 << 36)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'kc.bin'
            path.write_bytes(stock_with(*rows))
            result = subprocess.run([sys.executable, K27 / 'check-usbhost-stack.py', path], capture_output=True, text=True, timeout=30)
        self.assertEqual(result.stderr, '')
        return result.returncode, result.stdout

    def refused(self, bundles, *said):
        code, output = self.check(bundles)
        self.assertEqual(code, 1, output)
        for text in said:
            self.assertIn(text, output)
        return output

    def test_every_accessory_has_its_driver(self):
        code, output = self.check(collection())
        self.assertEqual(code, 0, output)

    def test_the_hid_fallback_leaves_a_security_key_to_the_extension(self):
        code, output = self.check(collection(), fallback_score=2000)
        self.assertEqual(code, 1, output)
        self.assertEqual(output.count("comes before Apple's HID driver extension"), 2, output)

    def test_the_keep_list_names_them(self):
        self.assertLessEqual({*ADDED}, {*(TOOLS / 'kc-keep.txt').read_text().split()})

    def test_each_kept_driver_is_needed(self):
        for name in ADDED:
            with self.subTest(driver=name):
                bundles = collection()
                del bundles[name]
                self.refused(bundles, f'{name} is not in the collection')

    def test_the_drivers_alone_are_not_enough_for_apple_accessories(self):
        bundles = collection()
        del bundles[RULES]
        output = self.refused(bundles)
        for what in ('Magic Trackpad, wired', 'Magic Trackpad click, Bluetooth', 'Magic Mouse, Bluetooth', 'Magic Keyboard, wired'):
            self.assertIn(f'{what}: no personality gives it to', output)

    def test_a_realtek_adapter_goes_to_the_patcher_before_the_composite_driver(self):
        bundles = collection()
        bundles[PATCHER][1]['Realtek'] = usb(PATCHER, 'IOUSBHostDevice', bDeviceClass=0)
        bundles[COMPOSITE][1]['composite']['IOProbeScore'] = 1    # a rule for the class alone no longer comes first
        self.refused(bundles, 'Realtek RTL8153 Ethernet: no personality', 'Realtek RTL8156 Ethernet: no personality')

    def test_a_magic_accessory_on_a_cable_is_not_a_plain_mouse_or_keyboard(self):
        for rule, what in (('1452 trackpad', 'Magic Trackpad touch, wired'), ('1452 keyboard', 'Magic Keyboard, wired')):
            with self.subTest(rule=rule):
                bundles = collection()
                del bundles[RULES][1][rule]['VendorID'], bundles[RULES][1][rule]['ProductIDArray']    # now less than the fallback
                self.refused(bundles, f'{what}: no personality gives it to')

    def test_a_rule_for_an_absent_driver_is_named(self):
        bundles = collection()
        bundles[RULES][1]['other'] = hid('com.apple.driver.absent', 0x05ac, [1], 1, 2)
        self.refused(bundles, 'personalities ("other") name com.apple.driver.absent, which is not in the collection')

    def test_the_boot_gates_still_cover_the_accessory_drivers_and_what_they_share(self):
        for name in (FAMILY, PATCHER, ACM, KEYS):
            with self.subTest(driver=name):
                bundles = copy.deepcopy(collection())
                bundles[name][1]['early'] = {'CFBundleIdentifier': name, 'IOProviderClass': 'IOResources', 'IOResourceMatch': 'IOKit'}
                self.refused(bundles, f'NOT INERT: {name} "early": IOResources personality not behind PianoUsbHostStack')


if __name__ == '__main__':
    unittest.main()
