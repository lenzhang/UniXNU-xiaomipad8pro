# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The files of one tablet: its boot menu, its identity and the device tree made from the release's."""
from pathlib import Path
import sys
import tomllib
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import device_tree  # noqa: E402
import identity  # noqa: E402
import menu_config  # noqa: E402

BOOT = {'root_match_volume_uuid': '11111111-2222-4333-8444-555555555555', 'boot-uuid': '8748FE31-7E7F-4BFA-A7E2-7A4F5E14D0F6',
        'owner-preboot-uuid': '66666666-2222-4333-8444-555555555555'}


def node(name, props=(), children=()):
    return [[['name', len(name) + 1, name.encode() + b'\0', None], *([key, len(value), value, None] for key, value in props)],
            list(children)]


def release_tree(tail=b'piano-a=1 piano-b=2\0', slots=device_tree.SLOTS):
    """A small device tree with the places a release's has."""
    matching = (b'<dict><key>IOPropertyMatch</key><dict><key>UUID</key><string>00000000-0000-0000-0000-000000000000</string></dict></dict>\0')
    return device_tree.boot_args.serialize(node('device-tree', [('serial-number', b'PLACEHOLDER\0')], [
        node('chosen', [('unique-chip-id', bytes(8)), ('root-matching', matching), ('piano-boot-args-macos', tail)],
             [node('memory-map', [(name, bytes(16)) for name in slots])]),
        node('arm-io')]))


class Menu(unittest.TestCase):
    def test_a_new_menu_starts_the_first_system(self):
        for systems, timeout in ((('macos',), 0), (('macos', 'linux', 'android'), 3)):
            menu = menu_config.set_macos(menu_config.generate(systems), 'EFI/UniXNU/Payloads/v-1', 'a=1 b')
            data = tomllib.loads(menu)
            self.assertEqual((data['boot']['default'], data['boot']['timeout'], data['entry'][0]['id']), ('macos', timeout, 'macos'))
            self.assertEqual('android' in menu_config.parse(menu), 'android' in systems)
            self.assertEqual(menu_config.macos_folder(menu), 'EFI/UniXNU/Payloads/v-1')

    def test_an_update_changes_only_macos(self):
        mine = '# mine\n[[entry]]\nid = "ubuntu"  # with a note\ntitle = "Ubuntu"\ntype = "linux"\npath = "Payloads/ubuntu/Image"\n'
        old = menu_config.set_macos(menu_config.generate(('macos', 'linux')), 'EFI/UniXNU/Payloads/v-1', 'a=1') + mine
        new = menu_config.set_macos(old, 'EFI/UniXNU/Payloads/v-2', 'a=2')
        entries = menu_config.parse(new)
        self.assertIn(mine, new)
        self.assertEqual((entries['macos']['path'], entries['macos']['args']), ('Payloads/v-2/kernel.macho', 'a=2'))
        # A menu written before W-527 has a Tools entry; the start menu has no such page any more.
        tools = '[[entry]]\nid = "tools"\ntitle = "Tools"\ntype = "action"\naction = "tools"\n'
        before = old.replace('[[entry]]\nid = "reset"', tools + '[[entry]]\nid = "reset"')
        self.assertIn('tools', menu_config.parse(before))
        self.assertEqual(menu_config.set_macos(before, 'EFI/UniXNU/Payloads/v-2', 'a=2'), new)
        self.assertNotIn('tools', entries)
        # There is no way back to the version before, also when an older tool wrote one.
        self.assertNotIn('Payloads/v-1', new)
        before = old + '[[entry]]\nid = "macos-rollback"\ntitle = "Before"\ntype = "macos"\npath = "Payloads/v-0/kernel.macho"\n'
        self.assertNotIn('macos-rollback', menu_config.parse(menu_config.set_macos(before, 'EFI/UniXNU/Payloads/v-2', 'a=2')))

    def test_what_the_user_changed_of_the_arguments_stays(self):
        self.assertEqual(menu_config.carry_args('a=1 b c=3', 'a=9 c=3 mine=1', 'a=2 b c=4 d'), 'a=9 c=4 d mine=1')

    def test_the_dynamic_island_stays_on_over_an_update(self):
        # piano-update's "island on" adds the word; were it moved to the device tree with the other piano- words, "island off" could not
        # take it out again, and the next update would not know it for the user's.
        product = tomllib.loads((device_tree.boot_args.DEVICE / 'configs/k273-adt.toml').read_text())['adt']['product']['u32']
        self.assertEqual(product['artwork-device-subtype'], 0)              # off is what a release's device tree says
        self.assertNotIn('partially-occluded-display', product)
        shipped = 'data-persist=2 piano-gpu=1'
        line = menu_config.carry_args(shipped, shipped + ' piano-island=1', 'data-persist=2 piano-gpu=1 piano-dpu=2')
        kept, tail = device_tree.boot_args.fit(line.split(), menu_config.MACOS, force=True)
        self.assertEqual((kept, tail), (['data-persist=2', 'piano-island=1', 'piano-boot-args=macos'], ['piano-gpu=1', 'piano-dpu=2']))
        self.assertNotIn('piano-island', menu_config.carry_args(shipped, shipped, 'data-persist=2'))

    def test_the_gears_this_tablet_must_not_use_stay_over_an_update(self):
        shipped = 'data-persist=2  piano-gpu=1'
        self.assertEqual(menu_config.ddr_gears(shipped, '', 0, 0), 'data-persist=2 piano-gpu=1')
        for live, skip, most, words in (
                ('', 4761, 0, 'piano-ddr-skip=4761'), ('', 0, 4224, 'piano-ddr-max=4224'),
                ('piano-ddr-skip=4761 piano-ddr-max=4224', 0, 0, 'piano-ddr-skip=4761 piano-ddr-max=4224'),      # an earlier run's
                ('piano-ddr-skip=4761 piano-ddr-max=3187', 3686, 4224, 'piano-ddr-skip=3686 piano-ddr-max=3187'),   # the mark is Android's word of now
                ('piano-ddr-max=4224', 0, 3187, 'piano-ddr-max=3187'), ('piano-ddr-max piano-ddr-skip=x', 0, 0, '')):
            with self.subTest(live=live, skip=skip, most=most):
                line = menu_config.ddr_gears(menu_config.carry_args('a', f'a {live}', 'a b'), live, skip, most)
                self.assertEqual(line, f'a b {words}'.strip())
        # As piano-island: in the device tree the next update would not find them.
        kept, tail = device_tree.boot_args.fit('piano-ddr-max=4224 piano-gpu=1 piano-ddr-skip=4761'.split(), menu_config.MACOS, force=True)
        self.assertEqual((kept, tail), (['piano-ddr-max=4224', 'piano-ddr-skip=4761', 'piano-boot-args=macos'], ['piano-gpu=1']))


class Identity(unittest.TestCase):
    def test_each_tablet_has_its_own_and_an_update_reads_it_back(self):
        first, second = (identity.load(identity.generate(wifi='020000000001')) for _ in range(2))
        self.assertEqual(first['wifi-address'], '020000000001')
        self.assertEqual(first['rom'], first['wifi-address'])
        self.assertEqual(second['rom'], second['wifi-address'])
        self.assertFalse({value for key, value in first.items() if key not in ('wifi-address', 'rom')} & set(second.values()))

    def test_an_identity_every_build_shared_is_not_kept(self):
        values = identity.load(identity.generate())
        shared = identity.text(dict(values, **{identity.CHIP: identity.unit_identity.DEFAULT_ECID}))
        other_rom = identity.text(dict(values, rom='020000000002'))
        for data, wrong in ((shared, 'every build shares'), (other_rom, 'rom is not wifi-address')):
            with self.assertRaisesRegex(ValueError, wrong):
                identity.load(data)
        # An update cannot change what the keychain hangs on; an installation makes a new Data volume and can.
        with self.assertRaisesRegex(ValueError, 'reinstall-macos'):
            identity.adopt(shared)
        new = identity.load(identity.adopt(shared, new_data=True))
        self.assertNotEqual(new[identity.CHIP], identity.unit_identity.DEFAULT_ECID)
        self.assertEqual({k: v for k, v in new.items() if k != identity.CHIP}, {k: v for k, v in values.items() if k != identity.CHIP})
        self.assertEqual(identity.load(identity.adopt(other_rom)), values)
        self.assertEqual(identity.adopt(identity.text(values)), identity.text(values))

    def test_a_cut_file_is_refused_without_its_values(self):
        data = identity.generate()
        for bad in (data[:len(data) // 2], b'', data.replace(b'unique-chip-id = "', b'unique-chip-id = "0')):
            with self.assertRaises(ValueError) as refused:
                identity.load(bad)
            for value in identity.load(data).values():
                self.assertNotIn(value, str(refused.exception))

    def test_generate_excludes_zero_and_the_shared_default_chip(self):
        default = bytes.fromhex(identity.unit_identity.DEFAULT_ECID)
        tokens = [bytes(8), default, default[::-1], b'\x11' * 8]
        index = [0]

        def token_bytes(n):
            if n != 8:
                return bytes([0x22]) * n
            value = tokens[min(index[0], len(tokens) - 1)]
            index[0] += 1
            return value

        with mock.patch.object(identity.secrets, 'token_bytes', side_effect=token_bytes):
            values = identity.load(identity.generate())
        self.assertEqual(values['unique-chip-id'], '11' * 8)
        self.assertNotIn(int(values['unique-chip-id'], 16), (0, int(identity.unit_identity.DEFAULT_ECID, 16)))
        self.assertEqual(index[0], len(tokens), 'zero and both byte orders of the shared default are refused')


class DeviceTree(unittest.TestCase):
    def test_it_gets_the_tablets_values_and_the_volumes(self):
        values = identity.load(identity.generate())
        raw = release_tree()
        root0, chosen0 = device_tree._load(raw)
        device_tree.put(chosen0, 'owner-systemos-uuid', b'00000000-0000-0000-0000-000000000000\0')
        tree = device_tree.personalise(device_tree.boot_args.serialize(root0), values, 'AB12', BOOT)
        root, chosen = device_tree._load(tree)
        self.assertIn(BOOT['root_match_volume_uuid'].encode(), device_tree.get(chosen, 'root-matching'))
        self.assertEqual(device_tree.get(chosen, 'owner-preboot-uuid'), BOOT['owner-preboot-uuid'].encode() + b'\0')
        self.assertIsNone(device_tree.get(chosen, 'owner-systemos-uuid'))
        self.assertEqual(device_tree.get(chosen, 'piano-hw-serial'), b'ab12\0')
        self.assertEqual(device_tree.boot_args.sets(tree), device_tree.boot_args.sets(release_tree()))
        # The random numbers of no two tablets start from the same bytes, and a release has none.
        seeds = {device_tree.get(device_tree._load(t)[1], device_tree.SEED) for t in (tree, device_tree.personalise(release_tree(), values, 'AB12', BOOT))}
        self.assertEqual([len(seed) for seed in seeds], [256, 256])
        self.assertEqual(device_tree.get(device_tree._load(device_tree.blank(tree))[1], device_tree.SEED), bytes(256))
        # What another tool of this repository installed keeps its identity: all of it but the unused platform UUID.
        again = identity.load(device_tree.installed_identity(tree))
        self.assertEqual({k: v for k, v in again.items() if k != 'platform-uuid'},
                         {k: v for k, v in values.items() if k != 'platform-uuid'})

    def test_a_kept_system_gets_the_product_of_the_release(self):
        # tablet 1, 2026-12-31: a macOS a computer installed kept the product values of its first day in every update
        load, dump = device_tree._load, device_tree.boot_args.serialize
        def tree(values, own=b''):  # noqa: E306
            root = load(release_tree())[0]
            device_tree.put(root, 'serial-number', own or b'PLACEHOLDER\0')
            root[1].insert(0, node('product', values))
            return dump(root)
        kept = tree([('product-name', b'Old\0'), ('gone', b'1')], b'MINE\0')
        root = load(device_tree.with_release(kept, tree([('product-name', b'New\0'), ('artwork-device-subtype', bytes(4))])))[0]
        self.assertEqual([(p[0], bytes(p[2])) for p in device_tree.child(root, 'product')[0] if p[0] != 'name'],
                         [('product-name', b'New\0'), ('artwork-device-subtype', bytes(4))])
        self.assertEqual(device_tree.get(root, 'serial-number'), b'MINE\0')
        self.assertEqual(len(root[1]), 3)
        self.assertEqual(device_tree.with_release(kept, release_tree()), kept)   # a release without the node changes nothing

    def test_a_kept_system_is_as_apple_internal_as_the_release(self):
        # W-530: an update brings a kept macOS the release's security policy too; its own values, and its volumes, stay
        load, dump = device_tree._load, device_tree.boot_args.serialize
        def tree(sip, internal, own=b'PLACEHOLDER\0'):  # noqa: E306
            root, chosen = load(release_tree())
            device_tree.put(root, 'serial-number', own)
            chosen[1].append(node('asmb', [('lp-sip0', sip.to_bytes(8, 'little')), ('lp-sip1', b'\1\0\0\0')]))
            if internal:
                device_tree.put(chosen, 'internal-use-only-unit', b'\1\0\0\0')
            return dump(root)
        fixed = tree(3, False, b'MINE\0')
        for sip, internal in ((0x13, True), (0x13, False), (3, True), (2, False), (3, False)):
            self.assertEqual(device_tree.with_release(tree(sip, internal, b'MINE\0'), tree(3, False)), fixed, (sip, internal))
        old = tree(0x13, True, b'MINE\0')
        self.assertEqual(device_tree.with_release(old, tree(0x13, True)), old)   # back to an older release: its kernel needs the bit
        self.assertEqual(device_tree.with_release(old, release_tree()), old)     # a release that says nothing changes nothing

    def test_a_release_without_the_places_is_refused(self):
        with self.assertRaisesRegex(ValueError, 'chip identity'):
            device_tree.personalise(release_tree().replace(b'unique-chip-id', b'unique-chip-xx'), identity.load(identity.generate()),
                                    'x', BOOT)
        self.assertIsNone(device_tree.installed_identity(release_tree()))

    def old_tree(self, chip, rom='0e0d0e0f1000'):
        values = {'serial-number': 'TESTSERIAL0', 'mlb-serial-number': 'TESTMLB000000000A',
                  'platform-uuid': '00000000-0000-4000-8000-000000000001',
                  'rom': rom, 'unique-chip-id': chip,
                  'wifi-address': '0e0d0e0f1000', 'bluetooth-address': '0e0d0e0f1002'}
        return values, device_tree.personalise(release_tree(), identity.parse(identity.text(values)), 'ab12', BOOT)

    def test_an_old_shared_chip_identity_migrates_to_a_unique_chip_and_wifi_rom(self):
        default = identity.unit_identity.DEFAULT_ECID
        for chip in (bytes.fromhex(default).hex(), bytes.fromhex(default)[::-1].hex()):
            with self.subTest(order=chip):
                values, tree = self.old_tree(chip, '0c0d0e0f1000')
                migrated = identity.load(device_tree.installed_identity(tree))
                self.assertEqual(migrated['serial-number'], values['serial-number'])
                self.assertEqual(migrated['mlb-serial-number'], values['mlb-serial-number'])
                self.assertEqual(migrated['wifi-address'], values['wifi-address'])
                self.assertEqual(migrated['bluetooth-address'], values['bluetooth-address'])
                self.assertEqual(migrated['rom'], migrated['wifi-address'])
                raw = bytes.fromhex(migrated['unique-chip-id'])
                self.assertTrue(any(raw))
                self.assertNotEqual(int.from_bytes(raw, 'big'), int(default, 16))
                self.assertNotEqual(int.from_bytes(raw, 'little'), int(default, 16))

    def test_an_installed_per_unit_chip_identity_keeps_its_rom(self):
        values, tree = self.old_tree('0123456789abcdef')
        again = identity.load(device_tree.installed_identity(tree))
        self.assertEqual(again['unique-chip-id'], values['unique-chip-id'])
        self.assertEqual(again['rom'], values['rom'])


if __name__ == '__main__':
    unittest.main()
