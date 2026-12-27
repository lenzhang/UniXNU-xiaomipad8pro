# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The files of one tablet: its boot menu, its identity and the device tree made from the release's."""
from pathlib import Path
import sys
import tomllib
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import device_tree  # noqa: E402
import identity  # noqa: E402
import menu_config  # noqa: E402

BOOT = {'root_match_volume_uuid': '11111111-2222-4333-8444-555555555555', 'boot-uuid': '8748FE31-7E7F-4BFA-A7E2-7A4F5E14D0F6',
        'owner-preboot-uuid': '66666666-2222-4333-8444-555555555555'}


def node(name, props=(), children=()):
    return [[['name', len(name) + 1, name.encode() + b'\0', None], *([key, len(value), value, None] for key, value in props)],
            list(children)]


def release_tree(tail=b'piano-a=1 piano-b=2\0'):
    """A small device tree with the places a release's has."""
    matching = (b'<dict><key>IOPropertyMatch</key><dict><key>UUID</key><string>00000000-0000-0000-0000-000000000000</string></dict></dict>\0')
    return device_tree.boot_args.serialize(node('device-tree', [('serial-number', b'PLACEHOLDER\0')], [
        node('chosen', [('unique-chip-id', bytes(8)), ('root-matching', matching), ('piano-boot-args-macos', tail)]),
        node('arm-io')]))


class Menu(unittest.TestCase):
    def test_a_new_menu_starts_the_first_system(self):
        for systems, timeout in ((('macos',), 0), (('macos', 'linux', 'android'), 5)):
            menu = menu_config.set_macos(menu_config.generate(systems), 'EFI/UniXNU/Payloads/v-1', 'a=1 b')
            data = tomllib.loads(menu)
            self.assertEqual((data['boot']['default'], data['boot']['timeout'], data['entry'][0]['id']), ('macos', timeout, 'macos'))
            self.assertEqual('android' in menu_config.parse(menu), 'android' in systems)
            self.assertEqual(menu_config.macos_folder(menu), 'EFI/UniXNU/Payloads/v-1')

    def test_an_update_changes_only_macos(self):
        mine = '# mine\n[[entry]]\nid = "ubuntu"  # with a note\ntitle = "Ubuntu"\ntype = "linux"\npath = "Payloads/ubuntu/Image"\n'
        old = menu_config.set_macos(menu_config.generate(('macos', 'linux')), 'EFI/UniXNU/Payloads/v-1', 'a=1') + mine
        new = menu_config.set_macos(old, 'EFI/UniXNU/Payloads/v-2', 'a=2', keep=True)
        entries = menu_config.parse(new)
        self.assertIn(mine, new)
        self.assertEqual((entries['macos']['path'], entries['macos-rollback']['path'], entries['macos-rollback']['args']),
                         ('Payloads/v-2/kernel.macho', 'Payloads/v-1/kernel.macho', 'a=1'))
        # Another system on the disk: the one before cannot start any more.
        self.assertNotIn('macos-rollback', menu_config.parse(menu_config.set_macos(new, 'EFI/UniXNU/Payloads/v-3', 'a=3')))

    def test_what_the_user_changed_of_the_arguments_stays(self):
        self.assertEqual(menu_config.carry_args('a=1 b c=3', 'a=9 c=3 mine=1', 'a=2 b c=4 d'), 'a=9 c=4 d mine=1')


class Identity(unittest.TestCase):
    def test_each_tablet_has_its_own_and_an_update_reads_it_back(self):
        first, second = (identity.load(identity.generate(wifi='020000000001')) for _ in range(2))
        self.assertEqual(first['wifi-address'], '020000000001')
        self.assertEqual(first['rom'], first['wifi-address'])
        self.assertEqual(second['rom'], second['wifi-address'])
        self.assertFalse({value for key, value in first.items() if key not in ('wifi-address', 'rom')} & set(second.values()))

    def test_a_cut_file_is_refused_without_its_values(self):
        data = identity.generate()
        for bad in (data[:len(data) // 2], b'', data.replace(b'unique-chip-id = "', b'unique-chip-id = "0')):
            with self.assertRaises(ValueError) as refused:
                identity.load(bad)
            for value in identity.load(data).values():
                self.assertNotIn(value, str(refused.exception))


class DeviceTree(unittest.TestCase):
    def test_it_gets_the_tablets_values_and_the_volumes(self):
        values = identity.load(identity.generate())
        tree = device_tree.personalise(release_tree(), values, 'AB12', BOOT)
        root, chosen = device_tree._load(tree)
        self.assertIn(BOOT['root_match_volume_uuid'].encode(), device_tree.get(chosen, 'root-matching'))
        self.assertEqual(device_tree.get(chosen, 'owner-preboot-uuid'), BOOT['owner-preboot-uuid'].encode() + b'\0')
        self.assertEqual(device_tree.get(chosen, 'piano-hw-serial'), b'ab12\0')
        self.assertEqual(device_tree.boot_args.sets(tree), device_tree.boot_args.sets(release_tree()))
        # What another tool of this repository installed keeps its identity: all of it but the unused platform UUID.
        again = identity.load(device_tree.installed_identity(tree))
        self.assertEqual({k: v for k, v in again.items() if k != 'platform-uuid'},
                         {k: v for k, v in values.items() if k != 'platform-uuid'})

    def test_a_release_without_the_places_is_refused(self):
        with self.assertRaisesRegex(ValueError, 'chip identity'):
            device_tree.personalise(release_tree().replace(b'unique-chip-id', b'unique-chip-xx'), identity.load(identity.generate()),
                                    'x', BOOT)
        self.assertIsNone(device_tree.installed_identity(release_tree()))


if __name__ == '__main__':
    unittest.main()
