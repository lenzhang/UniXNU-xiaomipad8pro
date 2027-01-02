#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 03964590 and 5671e13d, tests/installer/test_erhai_net.py.
# Changed: tooling/update/wifi.py instead of the installer's program.
"""What wpa_supplicant is told of the network an update joins."""
from pathlib import Path
import sys
import types
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import wifi  # noqa: E402


class Join(unittest.TestCase):
    def test_quotes_and_backslashes_reach_both_fields_as_typed(self):
        wpa = mock.Mock(ifname='wlan0')
        wpa.request.side_effect = lambda command: '0' if command == 'ADD_NETWORK' else 'OK'
        wpa.status.return_value = {'wpa_state': 'COMPLETED'}
        with mock.patch.object(wifi.subprocess, 'run', return_value=types.SimpleNamespace(returncode=0)):
            wifi.connect(wpa, 'home', 'abc"def\\ghi')
        wpa.request.assert_any_call('SET_NETWORK 0 psk "abc"def\\ghi"')
        wpa.request.assert_any_call('SET_NETWORK 0 sae_password "abc"def\\ghi"')


if __name__ == '__main__':
    unittest.main()
