# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""The scratch tablet of tooling/userland/test-stage.py for the rollback tests: a directory standing for /, a stand-in launchctl."""
import importlib.util
import tempfile
import unittest
from pathlib import Path

D = Path(__file__).resolve().parents[2]
STATE = '/private/var/db/piano-userland'
STAGING = '/private/var/piano/userland'
TOOL = '/usr/local/bin/fixture'
RELEASE_INSTALLER = D / 'tooling/w49-ultimate-installer/tablet/install-release.sh'


def by_path(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


fixtures = by_path('userland_test_fixtures', D / 'tooling/userland/test-stage.py')
stage = fixtures.stage


def tool(data, unit='fixture', dest=TOOL):
    return (unit, True, [(dest, '0755', data)])


def job(label, on, *, note=''):
    """A unit whose launchd job is on, or off as stage.py writes it."""
    extra = {} if on else {'Disabled': True}
    if note:
        extra['EnvironmentVariables'] = {'NOTE': note}
    return (label.rsplit('.', 1)[1], on, [(f'/Library/LaunchDaemons/{label}.plist', '0644', fixtures.job_plist(label, ['/usr/bin/true'], **extra))])


class ScratchTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix='rollback4-')
        self.addCleanup(temp.cleanup)
        self.tmp = Path(temp.name).resolve()

    def rig(self, name='rig', shell='/bin/sh'):
        rig = fixtures.Rig(self.tmp / name, shell)
        fixtures.write(rig.tmp / 'bin/id', '#!/bin/sh\necho 0\n', 0o755)
        return rig
