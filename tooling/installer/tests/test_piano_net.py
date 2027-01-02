#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tests/installer/test_erhai_net.py and test_network.py (the clock).
# Changed: names; the unit's address, a join and the clock's refusals.
"""piano-net against a stand-in for wpa_supplicant's control socket, which answers each request at its sender's address,
and its check that names resolve after the lease."""
import contextlib
import email.message
import importlib.machinery
import importlib.util
import io
import json
import os
from pathlib import Path
import socket
import sys
import tempfile
import threading
import time
import types
import unittest
from unittest import mock

REPO = Path(__file__).resolve().parents[3]


def load():
    loader = importlib.machinery.SourceFileLoader('piano_net', str(REPO / 'tooling/installer/piano-net'))
    spec = importlib.util.spec_from_loader('piano_net', loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


class ControlSocket(unittest.TestCase):
    def test_events_arriving_during_requests_are_delivered_in_order(self):
        net = load()
        with mock.patch.object(net.socket, 'socket') as sock, mock.patch.object(Path, 'exists', return_value=True):
            sock.return_value.recv.side_effect = [
                b'<3>CTRL-EVENT-SSID-TEMP-DISABLED reason=WRONG_KEY', b'wpa_state=SCANNING',
                b'<3>CTRL-EVENT-SCAN-RESULTS', b'OK', TimeoutError()]
            wpa = net.Supplicant('wlan0')
            self.assertEqual(wpa.status(), {'wpa_state': 'SCANNING'})
            self.assertEqual(wpa.request('SCAN'), 'OK')
            self.assertIn('reason=WRONG_KEY', wpa.event())
            self.assertEqual(wpa.event(), 'CTRL-EVENT-SCAN-RESULTS')
            self.assertIsNone(wpa.event())

    def test_status_leaves_an_idle_radio_alone(self):
        net = load()
        with mock.patch.object(net, 'interface', return_value='wlan0'), mock.patch.object(Path, 'exists', return_value=False), \
                mock.patch.object(net, 'Supplicant', side_effect=AssertionError), mock.patch.object(sys, 'argv', ['piano-net', 'status']), \
                contextlib.redirect_stdout(io.StringIO()) as output:
            net.main()
            self.assertIn('DISCONNECTED', output.getvalue())

    def test_hyphen_prefixed_wifi_credentials_are_positional(self):
        net = load()
        with mock.patch.object(net, 'interface', return_value='wlan0'), mock.patch.object(net, 'Supplicant') as wpa, \
                mock.patch.object(net, 'connect') as connect, mock.patch.object(sys, 'argv', ['piano-net', 'connect', '--',
                                                                                              '-Home', '-example01']):
            net.main()
            connect.assert_called_once_with(wpa.return_value, '-Home', '-example01')

    @unittest.skipUnless(sys.platform == 'linux', 'needs abstract socket names')
    def test_requests_get_their_replies(self):
        net = load()
        with tempfile.TemporaryDirectory() as tmp:
            net.CTRL = Path(tmp)
            server = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
            server.bind(str(net.CTRL / 'wlan0'))
            replies = {'STATUS': 'wpa_state=COMPLETED\nssid=home\nip_address=192.0.2.2\n'}

            def answer():
                for _ in replies:
                    request, sender = server.recvfrom(4096)
                    server.sendto(replies[request.decode()].encode(), sender)
            thread = threading.Thread(target=answer, daemon=True)
            thread.start()
            wpa = net.Supplicant('wlan0')
            self.assertEqual(wpa.status(), {'wpa_state': 'COMPLETED', 'ssid': 'home', 'ip_address': '192.0.2.2'})
            thread.join(5)
            server.close()


class Names(unittest.TestCase):
    def test_a_lease_without_dns_needs_a_proxy_given_by_address(self):
        net = load()
        cases = [('', None, 'dns'), ('', 'http://proxy.example:7890', 'dns'), ('', 'http://192.0.2.2:7890', None),
                 ('', 'http://[fd00::2]:7890', None), ('nameserver 192.0.2.1\n', None, None)]
        with tempfile.TemporaryDirectory() as tmp:
            net.RESOLV = Path(tmp) / 'resolv.conf'
            for resolv, proxy, reason in cases:
                net.RESOLV.write_text(resolv)
                proxies = {'http_proxy': proxy, 'https_proxy': proxy} if proxy else {}
                with mock.patch.dict(os.environ, proxies, clear=True):
                    if reason:
                        with self.assertRaises(SystemExit, msg=proxy) as stop:
                            net.check_names()
                        self.assertEqual(stop.exception.code, reason)
                    else:
                        net.check_names()



class Clock(unittest.TestCase):
    """set_clock with an answer's headers; the clock says 1970."""

    def clock(self, now=0, **headers):
        fields = email.message.Message()   # as http.client's: a field that is absent is None
        for name, value in headers.items():
            fields[name] = value
        reply = mock.MagicMock(headers=fields)
        reply.__enter__.return_value = reply
        with mock.patch('urllib.request.urlopen', return_value=reply) as asked, mock.patch('time.clock_settime') as settime, \
                mock.patch('time.time', return_value=now):
            load().set_clock()
        self.assertEqual(asked.call_args.args[0].full_url, 'http://captive.apple.com/hotspot-detect.html')
        return [call.args for call in settime.call_args_list]

    def test_the_age_of_a_cached_answer_counts(self):
        date = 'Thu, 24 Dec 2026 03:38:31 GMT'
        self.assertEqual(self.clock(Date=date, Age='40291'), [(time.CLOCK_REALTIME, 1798123802)])
        self.assertEqual(self.clock(Date=date), [(time.CLOCK_REALTIME, 1798083511)])

    def test_an_answer_without_a_date_or_with_a_wrong_one_leaves_the_clock(self):
        for headers in ({}, dict(Date='soon'), dict(Date='Thu, 24 Dec 2026 03:38:31 GMT', Age='old')):
            self.assertEqual(self.clock(**headers), [])

    def test_a_clock_that_is_right_is_left_alone(self):
        self.assertEqual(self.clock(now=1798083511 - 59, Date='Thu, 24 Dec 2026 03:38:31 GMT'), [])


class Address(unittest.TestCase):
    """The unit's factory address from the persist partition, before the radio comes up."""

    def address(self, text, mounts=True):
        net, calls = load(), []

        def run(command, **options):
            calls.append([str(word) for word in command[:-1]])
            if command[0] == 'mount' and mounts and text is not None:
                (Path(command[-1]) / 'wlan').mkdir()
                (Path(command[-1]) / 'wlan/wlan_mac.bin').write_text(text)
            return types.SimpleNamespace(returncode=0 if mounts else 32)
        with mock.patch.object(net.subprocess, 'run', run):
            return net.unit_address(), calls

    def test_stock_androids_file_is_read_and_the_partition_only_read(self):
        address, calls = self.address('wlan0=02AABBCCDDEE\nwlan1=02AABBCCDDEF\n')
        self.assertEqual(address, bytes.fromhex('02AABBCCDDEE').hex(':'))
        self.assertEqual(calls, [['mount', '-t', 'ext4', '-o', 'ro,noload', '/dev/disk/by-partlabel/persist'], ['umount']])

    def test_without_one_the_driver_keeps_its_own(self):
        self.assertIsNone(self.address('wlan0=02AABB\n')[0])
        self.assertIsNone(self.address(None)[0])
        self.assertEqual(self.address('', mounts=False), (None, [['mount', '-t', 'ext4', '-o', 'ro,noload', '/dev/disk/by-partlabel/persist']]))

    def test_the_installer_asks_for_it_before_the_radio_is_used(self):
        net = load()
        for address, printed in ((bytes(range(2, 8)).hex(':'), '020304050607\n'), (None, '')):
            with mock.patch.object(net, 'unit_address', lambda: address), mock.patch.object(net.sys, 'argv', ['piano-net', 'address']), \
                    mock.patch.object(net, 'Supplicant', side_effect=AssertionError), \
                    contextlib.redirect_stdout(io.StringIO()) as out:
                if address:
                    net.main()
                else:
                    self.assertRaises(SystemExit, net.main)
            self.assertEqual(out.getvalue(), printed)

    def test_the_radio_gets_it_before_it_comes_up(self):
        for address, first in ((bytes(range(2, 8)).hex(':'), 'address'), (None, 'up')):
            net, calls = load(), []
            with tempfile.TemporaryDirectory() as folder, mock.patch.object(net, 'CTRL', Path(folder) / 'ctrl'), \
                    mock.patch.object(net, 'CONF', Path(folder) / 'run/conf'), mock.patch.object(net.time, 'sleep'), \
                    mock.patch.object(net.socket, 'socket'), mock.patch.object(net.socket, 'AF_UNIX', 1, create=True), \
                    mock.patch.object(net, 'unit_address', lambda: address), \
                    mock.patch.object(net.subprocess, 'run', lambda command, **options: calls.append(command)):
                net.Supplicant('wlan0')
            self.assertEqual([c[4] for c in calls if c[0] == 'ip'], ['address', 'up'] if address else ['up'])
            self.assertEqual(([c[5] for c in calls if c[4] == 'address'], calls[0][4], calls[-1][0]),
                             ([address] if address else [], first, 'wpa_supplicant'))


class Supplicant:
    """wpa_supplicant's side of a join: the states STATUS reports, then the events."""
    ifname = 'wlan0'
    sock = mock.Mock()

    def __init__(self, states, events=()):
        self.states, self.events, self.asked = list(states), list(events), []

    def request(self, command):
        self.asked.append(command)
        return '0' if command == 'ADD_NETWORK' else 'OK'

    def status(self):
        return dict(wpa_state=self.states.pop(0) if len(self.states) > 1 else self.states[0])

    def event(self):
        return self.events.pop(0) if self.events else None


class Join(unittest.TestCase):
    def join(self, wpa, psk='secret', lease=0, resolv='nameserver 192.0.2.1\n'):
        net = load()
        net.set_clock = lambda: self.steps.append('clock')
        self.steps = []
        with tempfile.TemporaryDirectory() as tmp, \
                mock.patch.object(net.subprocess, 'run', lambda command, **options: types.SimpleNamespace(returncode=lease)), \
                mock.patch.dict(os.environ, {}, clear=True):
            net.RESOLV = Path(tmp) / 'resolv.conf'
            net.RESOLV.write_text(resolv)
            try:
                net.connect(wpa, 'home', psk)
            except SystemExit as stop:
                return stop.code

    def test_the_clock_is_set_once_names_resolve(self):
        wpa = Supplicant(['SCANNING', 'COMPLETED'])
        self.assertIsNone(self.join(wpa))
        self.assertEqual(self.steps, ['clock'])
        self.assertIn('SET_NETWORK 0 ssid 686f6d65', wpa.asked)
        self.assertIn('SET_NETWORK 0 key_mgmt WPA-PSK WPA-PSK-SHA256 SAE', wpa.asked)

    def test_each_failure_has_its_reason(self):
        self.assertEqual(self.join(Supplicant(['SCANNING'], ['CTRL-EVENT-SSID-TEMP-DISABLED id=0 reason=WRONG_KEY'])), 'auth')
        self.assertEqual(self.join(Supplicant(['COMPLETED']), lease=1), 'dhcp')
        self.assertEqual(self.join(Supplicant(['COMPLETED']), resolv=''), 'dns')
        self.assertEqual(self.steps, [])

    def test_an_open_network_needs_no_key(self):
        wpa = Supplicant(['COMPLETED'])
        self.join(wpa, psk='')
        self.assertIn('SET_NETWORK 0 key_mgmt NONE', wpa.asked)
        self.assertFalse([c for c in wpa.asked if 'psk' in c])

    def test_quotes_and_backslashes_reach_both_fields_as_typed(self):
        wpa = Supplicant(['COMPLETED'])
        self.join(wpa, psk='abc"def\\ghi é')
        for field in ('psk', 'sae_password'):
            self.assertIn(f'SET_NETWORK 0 {field} "abc"def\\ghi é"', wpa.asked)

    def test_the_last_name_of_a_scan_keeps_the_spaces_at_its_end(self):
        net = load()
        with mock.patch.object(net, 'CTRL'), mock.patch.object(net.socket, 'socket'):
            wpa = net.Supplicant('wlan0')
        wpa.sock.recv.side_effect = [b'OK\n', b'OK\n', b'<3>CTRL-EVENT-SCAN-RESULTS',
                                     b'bssid / frequency / signal level / flags / ssid\n'
                                     b'ap1\t5180\t-45\t[ESS]\tHome\nap2\t5180\t-65\t[ESS]\tHome \n']
        with contextlib.redirect_stdout(io.StringIO()) as output:
            net.scan(wpa)
        self.assertEqual([json.loads(line)['ssid'] for line in output.getvalue().splitlines()], ['Home', 'Home '])


if __name__ == '__main__':
    unittest.main()
