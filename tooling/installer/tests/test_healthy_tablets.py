# SPDX-License-Identifier: BSD-2-Clause-Patent
"""States a healthy tablet can be in that once stopped an installation (W-421): each goes on, or says what to do and writes nothing."""
import subprocess
import types
import unittest
from unittest import mock

import tablet_files
from tablet_files import Case, tablet
import stock_firmware


class Healthy(Case):
    def failing(self, app, start, error):
        """APP's shell, with ERROR in place of the commands that begin with START."""
        run = app.channel.run

        def fail(command, **kwargs):
            if command.startswith(start):
                raise error
            return run(command, **kwargs)
        return mock.patch.object(app.channel, 'run', fail)

    def test_optional_parts_that_fail_in_any_way_do_not_stop_the_installation(self):
        for error in (subprocess.TimeoutExpired('installer-device', 120), OSError(5, 'Input/output error'), KeyError('soc_id')):
            for command in ('installer-device sensors', 'piano-net address'):
                with self.subTest(command=command, error=type(error).__name__):
                    t = self.tablet()
                    app = self.app(t, 'install', 'android-macos')
                    with self.failing(app, command, error):
                        app.run()
                    self.assertEqual(('EFI/UniXNU/firmware/piano-sensors.pack' in t.files()) or any(
                        name.endswith('piano-sensors.pack') for name in t.files()), command != 'installer-device sensors')
                    self.assertTrue(t.boot().startswith(b'hook'))

    def test_a_partition_of_android_that_stays_busy_does_not_stop_what_was_read(self):
        shell = types.SimpleNamespace(run=mock.Mock(side_effect=RuntimeError('umount: busy')), path=lambda name: name)
        reader = stock_firmware.Stock(shell)
        reader.mounted = {'odm_a': 'x', 'vendor_a': 'y'}
        reader.close()
        self.assertEqual((reader.mounted, shell.run.call_count), ({}, 2))


if __name__ == '__main__':
    unittest.main()
