#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tests/installer/test_network.py and test_tablet.py (the release check).
# Changed: the session below instead of the whole server; developer previews.
"""The network of a session: the HTTP proxy typed on the Wi-Fi screen and every request through it, what the screen says when a join
fails, and the check for a newer release."""
import errno
import importlib.machinery
import importlib.util
import io
import json
import os
from pathlib import Path
import shlex
import socket
import subprocess
import sys
import tempfile
import threading
import unittest
from unittest import mock
import urllib.request

INSTALLER = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(INSTALLER))
import network  # noqa: E402
import transfer  # noqa: E402

PROXY_VARIABLES = ('http_proxy', 'https_proxy', 'HTTP_PROXY', 'HTTPS_PROXY', 'all_proxy', 'ALL_PROXY', 'no_proxy',
                   'NO_PROXY')
FCS_METADATA = {'com.apple.wkms.fcs-key-url': b'https://wkms-public.apple.com/fcs-keys/key'}


class Session(network.Network):
    """The screens of a session, as setup_server.Server keeps them."""

    missing = None   # setup_server.py's cache_check('missing_bytes')

    def cache_check(self, name, **options):
        return self.missing

    def __init__(self, send, net, latest=None):
        self.send_line, self.net, self.release = send, net, dict(version='0.2.0-dp2')
        self.mode, self.change, self.history, self.log = 'install', None, [], []
        self.history.append(self.welcome())
        self.found = threading.Event()
        if latest:
            self.latest_release = latest

    def send(self, message, remember=True):
        self.send_line(json.dumps(message))
        if remember:
            if self.history[-1]['screen'] == message['screen']:
                self.history.pop()
            self.history.append(message)

    def current(self):
        return self.history[-1]

    def welcome(self):
        return dict(screen='welcome', update_check=None)

    def confirm(self):
        return dict(screen='confirm', mode=self.mode)

    def report(self, text):
        self.log.append(text)

    def guarded(self, act, *args):
        act(*args)

    def find_release(self):
        super().find_release()
        self.found.set()


class Proxy(threading.Thread):
    """An HTTP proxy that keeps the first line of each request and refuses it."""

    def __init__(self):
        super().__init__(daemon=True)
        self.socket = socket.create_server(('127.0.0.1', 0))
        self.port = self.socket.getsockname()[1]
        self.lines = []

    def run(self):
        while True:
            try:
                connection, _ = self.socket.accept()
            except OSError:
                return
            with connection, connection.makefile('rb') as stream:
                lines = iter(stream.readline, b'')
                first = next(lines, b'').decode().strip()
                if not first:
                    continue
                self.lines.append(first)
                for line in lines:
                    if line in (b'\r\n', b'\n'):
                        break
                connection.sendall(b'HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\nConnection: close\r\n\r\n')

    def stop(self):
        # Closing alone leaves accept() blocked on a descriptor number the next test's socket may take over:
        # shutdown wakes it, and the join keeps this proxy from accepting that socket's connections.
        try:
            self.socket.shutdown(socket.SHUT_RDWR)
        except OSError as error:
            if error.errno != errno.ENOTCONN:
                raise
        self.socket.close()
        self.join()


def piano_net():
    loader = importlib.machinery.SourceFileLoader('piano_net', str(INSTALLER / 'piano-net'))
    module = importlib.util.module_from_spec(importlib.util.spec_from_loader('piano_net', loader))
    loader.exec_module(module)
    return module


class SessionProxy(unittest.TestCase):
    def setUp(self):
        environment = mock.patch.dict(os.environ)
        environment.start()
        self.addCleanup(environment.stop)
        for name in PROXY_VARIABLES:
            os.environ.pop(name, None)
        self.addCleanup(urllib.request.install_opener, None)
        self.proxy = Proxy()
        self.proxy.start()
        self.addCleanup(self.proxy.stop)
        self.dir = Path(tempfile.mkdtemp())
        self.addCleanup(subprocess.run, ['rm', '-rf', str(self.dir)])
        self.calls = self.dir / 'calls'
        net = self.dir / 'piano-net'
        net.write_text(f'#!/bin/sh\necho "$@" >>{self.calls}\n[ "$3" = no-dns ] && {{ echo dns; exit 1; }}\nexit 0\n')
        net.chmod(0o755)
        self.sent = []
        self.server = Session(self.sent.append, str(net))

    def join(self, proxy, ssid='home'):
        self.server.connect(ssid, 'secret', proxy)
        message = json.loads(self.sent[-1])
        return message.get('error') or message['screen']

    def test_every_request_of_the_session_goes_through_the_proxy(self):
        # A request before the proxy is typed leaves urllib an opener without one.
        page = self.dir / 'page'
        page.write_text('')
        urllib.request.urlopen(page.as_uri()).close()
        self.assertEqual(self.join(f'http://127.0.0.1:{self.proxy.port}'), 'confirm')

        piano_net().set_clock()
        with mock.patch.object(transfer.apple_aea, 'RETRIES', 1):
            with self.assertRaises(OSError):
                transfer.get('https://release.example/installer.img', self.dir / 'installer.img', transfer.Progress(None, 'download', 1))
            with self.assertRaises(OSError):
                transfer._fetch_inputs()['request']('https://updates.cdn-apple.com/r.ipsw', 0, 1)
            with self.assertRaises(OSError):
                transfer.apple_aea.fcs_key_pem(FCS_METADATA)

        self.assertEqual([line.split()[:2] for line in self.proxy.lines], [
            ['HEAD', 'http://captive.apple.com/hotspot-detect.html'], ['CONNECT', 'release.example:443'],
            ['CONNECT', 'updates.cdn-apple.com:443'], ['CONNECT', 'wkms-public.apple.com:443']])

    def test_an_empty_field_takes_the_proxy_away(self):
        self.assertEqual(self.join(f'127.0.0.1:{self.proxy.port}'), 'confirm')
        self.assertEqual(os.environ.get('https_proxy'), f'http://127.0.0.1:{self.proxy.port}')
        self.assertEqual(self.join(''), 'confirm')
        self.assertFalse(set(PROXY_VARIABLES) & set(os.environ))

    def test_a_proxy_not_host_and_port_is_refused_before_joining(self):
        for typed in ('192.0.2.2', '192.0.2.2:0', '192.0.2.2:65536', 'socks5://192.0.2.2:1080',
                      'http://192.0.2.2:7890/', 'proxy lan:8080'):
            self.assertEqual(self.join(typed), 'proxy', typed)
        self.assertFalse(self.calls.exists())

    def test_a_proxy_that_does_not_answer_is_reported_after_joining(self):
        closed = socket.create_server(('127.0.0.1', 0))
        port = closed.getsockname()[1]
        closed.close()
        self.assertEqual(self.join(f'127.0.0.1:{port}'), 'proxy')
        self.assertEqual(self.calls.read_text().split(), ['connect', '--', 'home', 'secret'])
        self.assertFalse(set(PROXY_VARIABLES) & set(os.environ))

    def test_a_network_that_was_not_joined_leaves_no_proxy(self):
        self.assertEqual(self.join(f'127.0.0.1:{self.proxy.port}', ssid='no-dns'), 'dns')
        self.assertFalse(set(PROXY_VARIABLES) & set(os.environ))
        self.assertFalse(self.server.reconnect_saved_wifi(dict(ssid='no-dns', psk='secret', proxy=f'127.0.0.1:{self.proxy.port}')))
        self.assertFalse(set(PROXY_VARIABLES) & set(os.environ))

    def test_hyphens_in_wifi_credentials(self):
        self.server.connect('-Home', '-example01', '')
        self.assertEqual(self.calls.read_text().split(), ['connect', '--', '-Home', '-example01'])

    def test_a_network_without_dns_is_reported(self):
        self.assertEqual(self.join('', ssid='no-dns'), 'dns')

    def test_the_password_is_not_in_the_log(self):
        self.join('')
        self.assertNotIn('secret', ' '.join(self.server.log))


class ReleaseCheck(unittest.TestCase):
    def test_the_newest_published_release_with_both_files_is_the_latest(self):
        def release(tag, *assets, draft=False):
            return dict(tag_name=tag, draft=draft, prerelease=True,
                        assets=[dict(name=name, browser_download_url=f'https://x/{tag}/{name}') for name in assets])
        both = ('PREBUILT-SHA256SUMS', 'installer.img')
        releases = [release('v0.18.0', *both, draft=True), release('v0.17.11', both[0]), release('v0.17.9', *both),
                    release('v0.17.10', *both), release('nightly', *both)]
        for entries, want in ((releases, '0.17.10'), ([], None)):
            with mock.patch.object(network.urllib.request, 'urlopen', return_value=io.BytesIO(json.dumps(entries).encode())):
                got = network.latest_release()
            self.assertEqual(got and got['version'], want)
        self.assertIsNone(network.parse_version('nightly'))

    def test_a_developer_preview_comes_before_its_release(self):
        order = ['v0.1.9', '0.2.0-dp2', 'v0.2.0-dp10', '0.2.0-rc', 'v0.2.0-rc1', '0.2.0-rc.2', '0.2.0', '0.2.1-dp1']
        self.assertEqual(sorted(reversed(order), key=network.parse_version), order)
        self.assertEqual(network.parse_version('1.0.0-rc'), network.parse_version('v1.0.0-rc0'))
        self.assertIsNone(network.parse_version('1.0.0-rc.'))
        self.assertIsNone(network.parse_version('1.0.0-dp'))
        entry = dict(tag_name='v1.0.0-rc', assets=[dict(name=n, browser_download_url=n) for n in ('PREBUILT-SHA256SUMS', 'installer.img')])
        with mock.patch.object(network.urllib.request, 'urlopen', return_value=io.BytesIO(json.dumps([entry]).encode())):
            self.assertEqual(network.latest_release()['version'], '1.0.0-rc')

    def check(self, latest, online=True):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        state = Path(folder.name) / 'state'
        state.write_text('{"state":"COMPLETED","ip":"192.0.2.2"}' if online else '{"state":"DISCONNECTED"}')
        net = Path(folder.name) / 'piano-net'
        net.write_text(f'#!/bin/sh\n[ "$1" != status ] || cat {shlex.quote(str(state))}\n')
        net.chmod(0o755)
        self.sent = []
        self.session = Session(lambda line: self.sent.append(json.loads(line)), str(net), latest)
        self.session.mode = 'check-update'
        self.assertEqual(self.session.online(), online)
        if online:
            self.session.check_for_update()
        else:
            self.session.connect('home', '', '')

    def found(self):
        self.assertTrue(self.session.found.wait(10))
        return self.sent[-1]

    def test_what_a_check_finds_is_shown(self):
        self.check(lambda: dict(version='0.2.0-dp2'))
        self.assertEqual(self.found()['update_check'], dict(state='up_to_date', version='0.2.0-dp2', detail=None))
        self.assertIsNone(self.session.current()['update_check'])   # Back shows the screen without it
        self.check(lambda: dict(version='0.2.0'), online=False)
        self.assertEqual(self.found(), dict(screen='confirm', mode='update-installer'))
        self.assertEqual(self.session.target_release, dict(version='0.2.0'))

    def test_a_check_that_the_user_left_does_not_change_the_screen(self):
        answer = threading.Event()
        self.check(lambda: answer.wait(10) and dict(version='0.3.0'))
        self.session.checking = None
        answer.set()
        self.assertEqual(self.found()['update_check']['state'], 'checking')
        self.assertIsNone(self.session.target_release)

    def test_a_server_that_does_not_answer_ends_the_check(self):
        with socket.create_server(('127.0.0.1', 0)) as silent, mock.patch.object(network, 'RELEASE_TIMEOUT', 0.2):
            self.check(lambda: network.latest_release('http://127.0.0.1:%d/' % silent.getsockname()[1]))
            shown = self.found()
        self.assertEqual(shown['update_check']['state'], 'error')
        self.assertIn('timed out', shown['update_check']['detail'])

    def test_what_a_step_downloads_is_said_before_it(self):
        self.check(lambda: None)
        self.session.esp = dict(environment=True)
        self.session.probe = mock.Mock()
        self.session.probe.assembly.return_value = dict(update_bytes=lambda sizes: 45 << 20)
        sizes = {}
        for mode, change in (('install', None), ('update', None), ('update', dict(to='27.3')), ('update-installer', None)):
            self.session.mode, self.session.change = mode, change
            sizes[mode, bool(change)] = self.session.wifi()['download_mib']
        self.assertEqual(sizes, {('install', False): 13312, ('update', False): 45, ('update', True): 13312, ('update-installer', False): 96})
        # W-470: a computer had brought everything but Apple's 33 MB, and the page asked for a network for "about 170 MiB".
        self.session.mode, self.session.change, self.session.missing = 'update', None, 33 << 20
        self.assertEqual(self.session.wifi()['download_mib'], 33)


if __name__ == '__main__':
    unittest.main()
