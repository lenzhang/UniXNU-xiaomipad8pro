#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 Leo Zhang. All rights reserved.
"""piano-bt-probe's commands against simulated Bluetooth, audio and HID.

The real probe.m is linked with simulated-bluetooth.mm in place of the frameworks, so no command can reach this Mac's own
Bluetooth, audio or input devices. Every run also checks that no whole address, name or identifier is printed. In a tree whose
driver has StockH4.h, LE links and their counters go through it.
"""
import json
import os
import platform
import plistlib
import re
import shutil
import subprocess
import tempfile
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parents[1]
DRIVER = HERE.parents[2] / 'package/PianoBluetooth'
STOCK_H4 = (DRIVER / 'StockH4.h').exists()


def address(*octets):
    return '-'.join(octets)


HEADSET, KEYBOARD, PHONE, NEW = (address('02', '11', '22', '33', *tail) for tail in (('44', 'a1'), ('55', 'b2'), ('66', 'c3'), ('77', 'd4')))
SENSOR_ID = '-'.join(('5C0A1B2C', '3D4E', '4F60', '8172', '93A4B5C6D7E8'))


def device(where, name, **facts):
    return dict({'address': where, 'name': name, 'cod': 0x240404, 'paired': False, 'connected': False}, **facts)


def bonds():
    return [device(HEADSET, 'Test Headset', paired=True), device(KEYBOARD, 'Test Keyboard', paired=True, connected=True, cod=0x002540),
            device(PHONE, 'Test Phone', paired=True, cod=0x5a020c)]


def sensor(**facts):
    services = [{'uuid': '180A', 'characteristics': [{'uuid': '2A29', 'read': True, 'bytes': 9}, {'uuid': '2A24', 'read': True, 'bytes': 180}]},
                {'uuid': '180F', 'characteristics': [{'uuid': '2A19', 'read': True, 'bytes': 1}, {'uuid': '2A1B', 'read': False}]}]
    return dict({'name': 'Test Sensor', 'id': SENSOR_ID, 'services': services}, **facts)


@unittest.skipUnless(platform.system() == 'Darwin' and shutil.which('xcrun'), 'needs the macOS SDK')
class ProbeCommands(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix='bt-probe-commands ')
        cls.addClassCleanup(cls.tmp.cleanup)
        d = Path(cls.tmp.name)
        cls.exe = d / 'piano-bt-probe'
        sdk = subprocess.run(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], check=True, capture_output=True, text=True).stdout.strip()
        base = ['xcrun', '--sdk', 'macosx', 'clang++', '-arch', platform.machine(), '-mmacosx-version-min=14.0', '-isysroot', sdk, '-O1',
                '-Wall', '-Wextra', '-Werror', '-fobjc-arc', '-fblocks']
        jobs = [subprocess.Popen([*base, '-x', 'objective-c', '-c', str(HERE / 'probe.m'), '-o', str(d / 'probe.o')]),
                subprocess.Popen([*base, '-std=c++20', '-Wno-unused-parameter', '-I', str(DRIVER), '-c',
                                  str(HERE / 'tests/simulated-bluetooth.mm'), '-o', str(d / 'sim.o')])]
        if any([j.wait(timeout=900) for j in jobs]):
            raise AssertionError('the probe or its simulation does not compile')
        subprocess.run([*base, str(d / 'probe.o'), str(d / 'sim.o'), '-framework', 'Foundation', '-o', str(cls.exe)], check=True, timeout=900)

    def run_probe(self, *args, **scenario):
        """Exit status, {mode: last fields}, all lines, the state afterwards."""
        scenario.setdefault('devices', bonds())
        path = Path(tempfile.mkdtemp(dir=self.tmp.name)) / 'scenario.json'
        path.write_text(json.dumps(scenario))
        r = subprocess.run([str(self.exe), *args], capture_output=True, text=True, timeout=300, env=dict(os.environ, PIANO_BT_SIM=str(path)))
        self.assertGreaterEqual(r.returncode, 0, r.stderr)
        out = r.stdout + r.stderr
        for d in scenario['devices']:
            for secret in (d['address'], d['address'].replace('-', ':'), d['address'].replace('-', ''), d['name']):
                self.assertNotIn(secret.lower(), out.lower(), args)
        for p in scenario.get('le', []):
            self.assertNotIn(p['id'].lower(), out.lower())
            self.assertNotIn(p.get('name', p['id']).lower(), out.lower())
        fields = {}
        for line in r.stdout.splitlines():
            m = re.fullmatch(r'piano-bt-path1 (\S+): (.*)', line)
            self.assertTrue(m, line)
            fields.setdefault(m[1], {}).update(f.split('=', 1) for f in m[2].split() if '=' in f)
        return r.returncode, fields, r.stdout + r.stderr, json.loads(Path(str(path) + '.out').read_text())

    def others(self, state, but=None):
        """Every bond but one is what it was."""
        for before in bonds():
            if before['address'] != but:
                self.assertIn(before, state['devices'])

    def test_nothing_of_the_host_is_linked(self):
        libraries = subprocess.run(['otool', '-L', str(self.exe)], check=True, capture_output=True, text=True).stdout
        self.assertNotRegex(libraries, 'Bluetooth|CoreAudio|IOKit')

    def test_the_staged_build(self):
        """build.sh against the real frameworks, with codesign replaced by a recorder: nothing is signed, and nothing built is run."""
        d = Path(tempfile.mkdtemp(dir=self.tmp.name))
        (d / 'codesign').write_text('#!/bin/sh\necho "$@" >> "$0.log"\n')
        (d / 'codesign').chmod(0o755)
        r = subprocess.run(['bash', str(HERE / 'build.sh'), str(d / 'out')], capture_output=True, text=True, timeout=900,
                           env=dict(os.environ, PATH=f'{d}:{os.environ["PATH"]}'))
        self.assertEqual((r.returncode, r.stdout), (0, f'{d}/out/piano-bt-probe\n'), r.stderr)
        libraries = subprocess.run(['otool', '-L', str(d / 'out/piano-bt-probe')], check=True, capture_output=True, text=True).stdout
        for framework in ('IOBluetooth', 'CoreBluetooth', 'CoreAudio', 'IOKit'):
            self.assertIn(f'/{framework}.framework/', libraries)
        self.assertIn('--entitlements %s/piano-bt-probe.entitlements' % HERE, (d / 'codesign.log').read_text().splitlines()[0])
        self.assertEqual(plistlib.loads((HERE / 'piano-bt-probe.entitlements').read_bytes()),
                         {'com.apple.private.security.no-container': True,
                          'com.apple.private.tcc.allow': ['kTCCServiceBluetoothAlways', 'kTCCServiceListenEvent']})

    def test_argument_errors(self):
        a = NEW
        wrong = ((), ('--pair',), ('--pair', a, '4'), ('--pair', a, '121'), ('--pair', a, '30', 'x'), ('--pair', 'bad'), ('--pair', a[:-1]),
                 ('--unpair',), ('--unpair', a[:-1]), ('--unpair', a, 'x'), ('--unpair', 'all'), ('--unpair', ''),
                 ('--connect',), ('--connect', 'bad'), ('--connect', a, '5'),
                 ('--power',), ('--power', '2'), ('--power', 'on'), ('--power', ''), ('--power', '1', '1'), ('--power', '01'),
                 ('--le-connect',), ('--le-connect', ''), ('--le-connect', 'x', 'y'),
                 ('--tone',), ('--tone', '440'), ('--tone', '99', '1'), ('--tone', '16001', '1'), ('--tone', '440', '0'), ('--tone', '440', '31'),
                 ('--tone', '440x', '1'), ('--tone', '440', '1', 'bad'), ('--tone', '440', '1', a, 'x'),
                 ('--scan', '0'), ('--scan', '31'), ('--status', 'x'), ('--paired', 'bad'), ('--paired', a, 'x'),
                 ('--hid-connect', a, '30', 'seize'), ('--hid-connect', a, '121'), ('--hid-watch', a, '301'), ('--hid-watch', a),
                 ('--le-pair', 'bad', '30'), ('--le-pair', a, '200'), ('--le-read', a, '30'), ('--hid-watch', 'entry=0x', '30'),
                 ('--hid-watch', 'entry=0xzz', '30'), ('--hid-watch', 'entry=0x10', '0'), ('--hid-watch', a, '30', 'product='),
                 ('--hid-watch', a, '30', 'name=x'), ('--hid-watch', 'entry=0x10', '30', 'product=x'),
                 ('--hid-watch', a, '30', 'product=' + 'x' * 65), ('--hid-watch', a, '30', 'product=x', 'y'))
        with ThreadPoolExecutor(4) as pool:
            results = list(pool.map(lambda args: self.run_probe(*args), wrong))
        for args, (code, fields, text, state) in zip(wrong, results):
            self.assertEqual((code, fields, state['calls']), (2, {}, []), args)
            for command in ('--status', '--power 0|1', '--unpair ADDR', '--scan SECONDS', '--pair ADDR', '--connect ADDR',
                            '--le-connect NAME-OR-ID', '--tone HZ', '--hid-watch ADDR'):
                self.assertIn(command, text)

    def test_status(self):
        for scenario, want in (({}, 0), ({'power': 0}, 3), ({'authorization': 0}, 5)):
            code, _, _, state = self.run_probe('--status', **scenario)
            self.assertEqual((code, state['calls']), (want, []))

    def test_not_authorized(self):
        for args in (('--pair', NEW), ('--unpair', HEADSET), ('--connect', HEADSET), ('--power', '0'), ('--le-connect', 'sensor')):
            code, _, _, state = self.run_probe(*args, authorization=2, le=[sensor()])
            self.assertEqual((code, state['calls'], state['power']), (5, [], 1), args)
            self.others(state)

    def test_power(self):
        code, fields, _, state = self.run_probe('--power', '0')
        self.assertEqual((code, state['calls'], state['power']), (0, ['power 0'], 0))
        self.assertEqual((fields['power']['power_before'], fields['power']['power'], fields['power']['preference']), ('1', '0', '0'))
        self.assertEqual([d['paired'] for d in state['devices']], [True] * 3)   # links end with the radio, bonds do not
        self.assertFalse(any(d['connected'] for d in state['devices']))
        # Off is where on starts from.
        code, fields, _, state = self.run_probe('--power', '1', power=0, powerSeconds=8)
        self.assertEqual((code, state['calls'], state['power'], fields['power']['power_before']), (0, ['power 1'], 1, '0'))
        self.assertLess(state['seconds'], 9)
        code, _, _, state = self.run_probe('--power', '1')
        self.assertEqual((code, state['power']), (0, 1))
        self.others(state)
        # A controller that does not follow is an error, whatever the preference says.
        code, fields, _, state = self.run_probe('--power', '1', power=0, powerStuck=True)
        self.assertEqual((code, fields['power']['power'], fields['power']['preference']), (4, '0', '1'))
        self.assertLess(state['seconds'], 15)

    def test_unpair_takes_one_bond(self):
        for form in (KEYBOARD, KEYBOARD.upper(), KEYBOARD.replace('-', ':'), KEYBOARD.replace('-', '')):
            code, fields, _, state = self.run_probe('--unpair', form)
            self.assertEqual((code, state['calls']), (0, ['close ' + KEYBOARD, 'remove %s connected=0' % KEYBOARD]))
            self.assertEqual((fields['unpair']['paired_before'], fields['unpair']['paired_after']), ('1', '0'))
            self.others(state, but=KEYBOARD)
        code, _, _, state = self.run_probe('--unpair', HEADSET)   # not connected: nothing to close
        self.assertEqual((code, state['calls']), (0, ['remove %s connected=0' % HEADSET]))
        self.others(state, but=HEADSET)

    def test_unpair_without_a_bond(self):
        for where in (NEW, KEYBOARD[:-1] + '3'):   # one digit from a bond's
            code, _, _, state = self.run_probe('--unpair', where)
            self.assertEqual((code, state['calls']), (0, []))
            self.others(state)
        devices = bonds()
        devices[0]['removeFails'] = True
        code, fields, _, state = self.run_probe('--unpair', HEADSET, devices=devices)
        self.assertEqual((code, fields['unpair']['paired_after'], fields['unpair']['in_paired_list']), (4, '1', '1'))

    def pair(self, *args, scenario=None, **facts):
        return self.run_probe('--pair', NEW, *args, devices=bonds() + [device(NEW, 'Test Speaker', **facts)], **(scenario or {}))

    def test_pair_connects(self):
        for asks, reply in (('confirm', ['confirm %s 1' % NEW]), ('pin', ['pin %s 0000' % NEW]), ('', [])):
            for args in ((), ('30',)):
                code, fields, _, state = self.pair(*args, asks=asks)
                self.assertEqual(code, 0)
                self.assertEqual(state['calls'], ['pair ' + NEW, *reply, 'open %s target=0 slots=8192 authenticate=1' % NEW, 'audio ' + NEW])
                self.assertEqual((fields['pair']['paired'], fields['pair']['connected']), ('1', '1'))
                self.others(state)
        code, _, _, state = self.pair(pairConnects=True)   # the link of the pairing is kept
        self.assertEqual((code, state['calls']), (0, ['pair ' + NEW, 'audio ' + NEW]))

    def test_pair_fails(self):
        code, fields, _, state = self.pair(asks='confirm', pairError=0xe00002ed)
        self.assertEqual((code, state['calls']), (4, ['pair ' + NEW, 'confirm %s 1' % NEW]))
        self.assertEqual((fields['pair']['error'], fields['pair']['paired']), ('0xe00002ed', '0'))
        self.others(state)
        code, fields, _, state = self.pair(asks='nothing')
        self.assertEqual((code, state['calls'], fields['pair']['timed_out']), (4, ['pair ' + NEW, 'pair-stop ' + NEW], '1'))
        self.assertTrue(25 <= state['seconds'] < 30, state['seconds'])
        code, fields, _, state = self.pair(openError=0xe00002bc)
        self.assertEqual((code, fields['pair']['paired'], fields['pair']['connected'], state['calls'][-1][:4]), (4, '1', '0', 'open'))
        code, _, _, state = self.pair(scenario={'power': 0})
        self.assertEqual((code, state['calls']), (3, []))

    def test_pair_answers_only_its_device(self):
        code, fields, _, state = self.pair(asks='confirm', scenario={'strangerAsks': True, 'stranger': PHONE})
        self.assertEqual((code, fields['pair']['refused']), (0, '2'))
        self.assertEqual([c for c in state['calls'] if PHONE in c], ['confirm %s 0' % PHONE])
        self.others(state)
        code, _, _, state = self.run_probe('--pair', HEADSET)
        self.assertEqual((code, state['calls']), (0, []))
        self.others(state)

    def test_connect(self):
        code, fields, _, state = self.run_probe('--connect', HEADSET)
        self.assertEqual((code, state['calls']), (0, ['open %s target=0 slots=8192 authenticate=1' % HEADSET, 'audio ' + HEADSET]))
        self.assertEqual((fields['connect']['already_paired'], fields['connect']['connected']), ('1', '1'))
        self.others(state, but=HEADSET)
        code, _, _, state = self.run_probe('--connect', KEYBOARD)
        self.assertEqual((code, state['calls']), (0, ['audio ' + KEYBOARD]))
        code, fields, _, state = self.run_probe('--connect', NEW)   # no bond: it does not make one
        self.assertEqual((code, state['calls'], fields['connect']['error']), (4, [], '0xe00002f0'))
        self.others(state)
        devices = bonds()
        devices[0]['openError'] = 0xe00002bc
        code, fields, _, state = self.run_probe('--connect', HEADSET, devices=devices)
        self.assertEqual((code, len(state['calls']), fields['connect']['error']), (4, 1, '0xe00002bc'))
        self.assertTrue(state['devices'][0]['paired'])
        code, _, _, state = self.run_probe('--connect', HEADSET, power=0)
        self.assertEqual((code, state['calls']), (3, []))

    def test_le_connect(self):
        for text, facts, by in (('test sens', {}, 'name'), ('ALIAS', {'advertised': 'sim alias'}, 'advertised-name'), (SENSOR_ID[:8], {}, 'identifier')):
            stranger = {'name': 'Other', 'id': SENSOR_ID.replace('5C0A', 'EEEE'), 'services': []}
            code, fields, _, state = self.run_probe('--le-connect', text, le=[stranger, sensor(**facts)])
            f = fields['le-connect']
            self.assertEqual((code, f['by'], f['survived'], f['services'], f['reads'], f['read_max']), (0, by, '1', '2', '3', '180'))
            self.assertEqual(state['calls'], ['le-connect ' + SENSOR_ID, 'le-cancel ' + SENSOR_ID])
            self.assertGreater(float(f['t_ms']), 35000)   # beyond ATT's 30 s
            self.others(state)

    @unittest.skipUnless(STOCK_H4, "this tree's driver has no StockH4.h")
    def test_le_link_through_the_driver(self):
        # A passive peer: the driver completes the link, or GATT never starts. The mask the host gave is 0x1f.
        _, fields, _, _ = self.run_probe('--le-connect', 'sensor', le=[sensor()])
        f = fields['le-connect']
        self.assertEqual([f[k] for k in ('le_counters', 'le_connections', 'le_length_changes', 'le_phy_updates', 'le_ready_synth')],
                         ['1', '1', '0', '0', '2'])
        self.assertEqual([f[k] for k in ('le_masks', 'le_masks_patched', 'le_mask_from', 'le_mask_to')],
                         ['1', '1', '0x%016x' % 0x1f, '0x%016x' % 0x185f])
        # A peer whose events the controller reported needs none.
        code, fields, _, _ = self.run_probe('--le-connect', 'sensor', le=[sensor(reports=True)])
        f = fields['le-connect']
        self.assertEqual((code, f['le_length_changes'], f['le_phy_updates'], f['le_ready_synth']), (0, '1', '1', '0'))
        # A link lost before the driver next publishes is counted too.
        code, fields, _, _ = self.run_probe('--le-connect', 'sensor', le=[sensor(dropsAfter=1)])
        self.assertEqual((code, fields['le-connect']['le_connections'], fields['le-connect']['le_ready_synth']), (4, '1', '2'))

    @unittest.skipUnless(STOCK_H4, "this tree's driver has no StockH4.h")
    def test_counters_are_the_drivers(self):
        published = set(re.findall(r'setProperty\("(piano-bt-[a-z0-9-]+)"', (DRIVER / 'PianoBluetooth.cpp').read_text()))
        wanted = set(re.findall(r'"(piano-bt-(?:h4|radio)-[a-z0-9-]+)"', (HERE / 'probe.m').read_text()))
        self.assertEqual(len(wanted), 20)
        self.assertLessEqual(wanted, published)

    def test_le_connect_fails(self):
        for facts, want in (({'connectError': 14}, {'connected': '0', 'failed': '1'}), ({'silent': True}, {'connected': '0', 'failed': '0'}),
                            ({'dropsAfter': 28}, {'connected': '1', 'survived': '0', 'disconnected': '1'}),
                            ({'servicesError': 7}, {'connected': '1', 'survived': '0', 'failed': '1'}),
                            ({'services': []}, {'connected': '1', 'survived': '0', 'reads': '0'})):
            code, fields, _, state = self.run_probe('--le-connect', 'sensor', le=[sensor(**facts)], noDriver=True)
            self.assertEqual(code, 4, facts)
            self.assertLessEqual(want.items(), fields['le-connect'].items(), facts)
            self.assertEqual(fields['le-connect']['le_counters'], '0')
            self.assertEqual('le-cancel ' + SENSOR_ID in state['calls'], 'dropsAfter' not in facts, facts)
            self.assertLess(state['seconds'], 90)
        code, fields, _, state = self.run_probe('--le-connect', 'absent', le=[sensor()])
        self.assertEqual((code, fields['le-connect']['found'], state['calls']), (4, '0', []))
        code, _, _, state = self.run_probe('--le-connect', 'sensor', le=[sensor()], power=0)
        self.assertEqual((code, state['calls']), (3, []))

    AUDIO = [{'id': 40, 'uid': 'BuiltIn', 'channels': 2}, {'id': 50, 'uid': KEYBOARD + ':input', 'bluetooth': True, 'channels': 0},
             {'id': 60, 'uid': PHONE + ':output', 'bluetooth': True, 'channels': 2},
             {'id': 70, 'uid': HEADSET.upper() + ':output', 'bluetooth': True, 'channels': 2}]

    def test_tone(self):
        for args, output in ((('440', '2'), 60), (('1000', '1', HEADSET), 70)):
            code, fields, _, state = self.run_probe('--tone', *args, audio=self.AUDIO, defaultOutput=40)
            hz, seconds = int(args[0]), int(args[1])
            self.assertEqual((code, state['defaultOutput'], state['calls'][0], state['calls'][2]),
                             (0, 40, 'default-output %d' % output, 'default-output 40'))
            m = re.fullmatch(r'play /usr/bin/afplay output=%d rate=48000 bytes=%d whole=1 periods=(\d+) peak=(\d+)' % (output, 96000 * seconds),
                             state['calls'][1])
            self.assertTrue(m, state['calls'])
            self.assertAlmostEqual(int(m[1]), hz * seconds, delta=1)
            self.assertAlmostEqual(int(m[2]), 19660, delta=40)
            self.assertFalse(Path(state['played']).exists())
            self.assertEqual((fields['tone']['player_status'], fields['tone']['default_output_restored']), ('0', '1'))
            self.assertEqual(fields['tone']['addr_tail'], (HEADSET if output == 70 else PHONE)[-5:])

    def test_tone_fails(self):
        code, fields, _, state = self.run_probe('--tone', '440', '1', audio=self.AUDIO, defaultOutput=40, player=3)
        self.assertEqual((code, state['defaultOutput'], fields['tone']['player_status']), (3, 40, '3'))
        code, _, _, state = self.run_probe('--tone', '440', '1', audio=self.AUDIO, defaultOutput=40, outputRefused=True)
        self.assertEqual((code, state['calls'], state['defaultOutput']), (4, ['default-output 60'], 40))
        code, fields, _, state = self.run_probe('--tone', '440', '1', KEYBOARD, audio=self.AUDIO, defaultOutput=40)   # an input only
        self.assertEqual((code, state['calls'], fields['tone']['bluetooth_output']), (4, [], '0'))
        self.assertLess(state['seconds'], 13)
        late = [dict(d, appears=6) if d['id'] == 70 else d for d in self.AUDIO]
        code, _, _, state = self.run_probe('--tone', '440', '1', HEADSET, audio=late, defaultOutput=40)
        self.assertEqual((code, state['calls'][0]), (0, 'default-output 70'))

    def test_scan(self):
        devices = bonds() + [device(NEW, 'Test Speaker', discoverable=True), device(HEADSET[:-1] + '9', 'Second', discoverable=True)]
        code, fields, text, state = self.run_probe('--scan', '3', devices=devices, le=[sensor()])
        self.assertEqual((code, state['calls']), (0, []))
        self.assertEqual(re.findall(r'classic_found=1 addr_tail=(\S+)', text), [NEW[-5:], HEADSET[-5:-1] + '9'])
        self.assertEqual((fields['scan']['classic_reports'], fields['scan']['classic_unique'], fields['scan']['le_unique']), ('4', '2', '1'))
        self.others(state)

    def test_paired(self):
        code, fields, text, _ = self.run_probe('--paired', PHONE)
        self.assertEqual((code, fields['paired']['count'], fields['paired']['target_paired']), (0, '3', '1'))
        self.assertEqual(re.findall(r'addr_tail=(\S+)', text), [d['address'][-5:] for d in bonds()])
        self.assertEqual(self.run_probe('--paired', NEW)[0], 4)

    HID = {'Transport': 'Bluetooth', 'PrimaryUsagePage': 1, 'PrimaryUsage': 6, 'VendorID': 1, 'ProductID': 2}

    def test_hid_watch(self):
        colons = KEYBOARD.replace('-', ':').upper()
        for hid, args, opened, extra in (
                ([], (KEYBOARD, '5'), [], {'devices': '0', 'fallback': '0', 'bt_hid_seen': '0'}),
                ([dict(self.HID, SerialNumber=colons)], (KEYBOARD, '5'), [100], {'devices': '1', 'fallback': '0'}),
                ([dict(self.HID, Product='Pad Keys')], (KEYBOARD, '5', 'product=Pad Keys'), [100], {'devices': '1', 'fallback': '1'}),
                ([dict(self.HID, Product='Pad Keys')], (KEYBOARD, '5'), [], {'devices': '0', 'fallback': '0', 'bt_hid_seen': '1'}),
                ([dict(self.HID, Product='Pad Keys')] * 2, (KEYBOARD, '5', 'product=Pad Keys'), [], {'devices': '0', 'fallback': '0'}),
                ([dict(self.HID), dict(self.HID)], ('entry=0x65', '5'), [101], {'devices': '1'}),
                ([dict(self.HID)], ('entry=0x1', '5'), [], {'devices': '0'})):
            entries = [{'id': 100 + i, 'properties': p} for i, p in enumerate(hid)]
            code, fields, _, state = self.run_probe('--hid-watch', *args, hid=entries)
            self.assertEqual((code, state['calls']), (4, ['hid-open %d options=0' % e for e in opened]), args)   # no input: 4
            self.assertLessEqual(extra.items(), fields['hid-watch'].items(), (args, fields))
            self.assertEqual((fields['hid-watch']['armed'], fields['hid-watch']['idle_start_ms']), ('1', '5000'))


if __name__ == '__main__':
    unittest.main()
