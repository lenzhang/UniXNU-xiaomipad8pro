#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The environment starts the owner's updater when macOS asked for it, and only then."""
from importlib.machinery import SourceFileLoader
from importlib.util import module_from_spec, spec_from_loader
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from local import LocalSerial  # noqa: E402

spec = spec_from_loader('piano_setup', SourceFileLoader('piano_setup', str(Path(__file__).resolve().parents[1] / 'piano-setup')))
setup = module_from_spec(spec)
spec.loader.exec_module(setup)


class Shell(LocalSerial):
    mounts = True

    def __init__(self, root):
        super().__init__(root)
        self.commands = []

    def run(self, command, timeout=600, quiet=False):
        self.commands.append(command)
        if 'mount -t' in command:
            if not self.mounts:
                raise RuntimeError('mount: wrong fs type')
            self.path('/run/piano').mkdir(parents=True, exist_ok=True)
            self.path('/run/piano/shared').symlink_to(self.root / 'shared')
        elif command.startswith('umount'):
            self.path('/run/piano/shared').unlink()
        return ''


class Request(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        for name in (setup.UPDATER, setup.SHARED, '/shared/' + setup.REQUEST):
            path = self.root / name.lstrip('/')
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text('{}')
        for node, name in (('sda35', 'esp'), ('sda37', 'shared_data'), ('sdc12', 'boot_a')):
            place = self.root / 'sys/class/block' / node
            place.mkdir(parents=True)
            (place / 'uevent').write_text(f'DEVNAME={node}\nPARTNAME={name}\n')
        self.shell = Shell(self.root)

    def test_a_request_starts_the_updater_on_writable_partitions(self):
        self.assertTrue(setup.asked(self.shell))
        self.assertEqual(self.shell.commands, ['mkdir -p /run/piano/shared; mount -t hfsplus -o ro /dev/disk/by-partlabel/shared_data '
                                               '/run/piano/shared', 'umount /run/piano/shared'])
        self.shell.commands.clear()
        with mock.patch.object(setup.subprocess, 'run') as run:
            setup.update(self.shell)
        self.assertEqual(self.shell.commands, [f'blockdev --setrw /dev/{disk} && blockdev --setrw /dev/{part}'
                                               for disk, part in (('sda', 'sda35'), ('sda', 'sda37'), ('sdc', 'sdc12'))])
        self.assertEqual(run.call_args.args[0][1:], [str(self.root / setup.UPDATER.lstrip('/')), 'run'])

    def test_otherwise_the_interface_starts(self):
        (self.root / 'shared' / setup.REQUEST).unlink()
        self.assertFalse(setup.asked(self.shell))
        self.shell.mounts = False
        self.assertFalse(setup.asked(self.shell))
        self.shell.commands.clear()
        (self.root / setup.UPDATER.lstrip('/')).unlink()
        self.assertFalse(setup.asked(self.shell))
        self.assertEqual(self.shell.commands, [])


if __name__ == '__main__':
    unittest.main()
