# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""The error page's 提交反馈: what leaves the tablet, when, and what the user sees."""
import email
import email.policy
import http.server
import io
import json
import os
import tarfile
import threading
import unittest
from unittest import mock

import tablet_files  # noqa: F401  (puts tooling/installer on the path)
from board import REPO
import feedback
import setup_server as setup

VECTORS = json.loads((REPO / 'tooling/feedback/pii-vectors.json').read_text())
SECRETS = ('9f8e7d6c5b', '77665544aa', 'Lab Wi-Fi 5G', 'hunter22', 'zhangsan', '198.51.100.7', '02:00:5e:aa:bb:cc')   # privacy-scan: ok (made up)
LOG = ('00:00:01 cmdline androidboot.serialno=9f8e7d6c5b\n00:00:02 found 9f8e7d6c5b and "Lab Wi-Fi 5G"\n00:00:03 psk hunter22 for zhangsan\n'
       '00:00:04 lease 198.51.100.7 02:00:5e:aa:bb:cc\n00:00:05 fastboot 77665544aa\n00:00:06 ERROR No space left on device\n')   # privacy-scan: ok (made up)


class Inbox:
    """A stand-in for the Worker: keeps the requests, answers STATUS and BODY."""

    def __init__(self, status=200, body=b'{"ok":true}'):
        self.requests, inbox = [], self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_POST(self):
                data = self.rfile.read(int(self.headers['Content-Length']))
                inbox.requests.append((self.path, self.headers, data))
                self.send_response(status)
                if status == 302:
                    self.send_header('Location', '/elsewhere')
                self.end_headers()
                self.wfile.write(body)

            def do_GET(self):
                inbox.requests.append((self.path, self.headers, b''))
                self.send_response(200)
                self.end_headers()
                self.wfile.write(b'{"ok":true}')

            def log_message(self, *args):
                pass
        self.http = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
        self.url = f'http://127.0.0.1:{self.http.server_port}'
        threading.Thread(target=self.http.serve_forever, daemon=True).start()

    def close(self):
        self.http.shutdown()
        self.http.server_close()


def parts(headers, data):
    message = email.message_from_bytes(b'Content-Type: ' + headers['Content-Type'].encode() + b'\r\n\r\n' + data, policy=email.policy.default)
    return {part.get_param('name', header='content-disposition'): part.get_payload(decode=True) for part in message.iter_parts()}


class FeedbackTest(unittest.TestCase):
    def setUp(self):
        patch = mock.patch.dict(os.environ, no_proxy='127.0.0.1')
        patch.start()
        self.addCleanup(patch.stop)

    def inbox(self, *args):
        inbox = Inbox(*args)
        self.addCleanup(inbox.close)
        return inbox

    def server(self, url, online=True):
        """A server on its error screen, and what it has sent to the interface."""
        patch = mock.patch.object(feedback, 'endpoint', lambda: url)
        patch.start()
        self.addCleanup(patch.stop)
        sent = []
        server = setup.Server(sent.append, net='/nonexistent/piano-net', mark=lambda: None, release=dict(version='1.3.1', macos='27.3 (26C62)'))
        server.online = lambda: online
        server.probe = mock.Mock(path=lambda path: mock.Mock(read_text=lambda: 'androidboot.serialno=77665544aa quiet'))
        server.history = [dict(screen='welcome', device=dict(ram_gb=12, disk_gb=256)), dict(screen='wifi', networks=[dict(ssid='Lab Wi-Fi 5G')])]
        server.last_wifi = dict(ssid='Lab Wi-Fi 5G', psk='hunter22', proxy='')
        server.account = dict(user='zhangsan', password='hunter22')   # privacy-scan: ok (made up)
        server.log.write(LOG)
        server.fail('assemble', RuntimeError('No space left on device for zhangsan'))
        return server, sent

    def press(self, server):
        server.handle(dict(action='feedback'))
        server.sender.join(20)

    def test_the_shared_vectors(self):
        for case in VECTORS['leaks']:
            text = feedback.sanitize(case['text'])
            for word in case['gone']:
                self.assertNotIn(word, text, case['text'])
            for word in case.get('kept', []):
                self.assertIn(word, text, case['text'])
            self.assertEqual(feedback.sanitize(text), text)
        for text in VECTORS['keeps']:
            self.assertEqual(feedback.sanitize(text), text)

    def test_what_the_downloads_say_about_wrong_pieces_is_kept(self):
        for line in ('PIECE 141-78788-090.dmg.aea 217: wrong on arrival',
                     'PIECE 141-78788-090.dmg.aea 217: wrong when read back from the storage',
                     'PIECE 141-78788-090.dmg.aea 217: right now; on the storage 4096 bytes (16302 bits) from 28311552 to 28315647 of '
                     '33554432, in 1 pages of 4 KiB: 1 wrong as a whole, 0 blank'):
            self.assertEqual(feedback.sanitize(line), line)

    def test_known_names_do_not_split_addresses_and_common_passwords_are_still_private(self):
        known = [('alice', '<user>'), ('3fa9', '<SSID>'), ('admin', '<REDACTED>')]
        self.assertEqual(feedback.sanitize('alice@example.com fe80::3fa9%en0 admin', known), '<EMAIL> <IPV6> <REDACTED>')

    def test_nothing_is_sent_until_the_button_and_then_once_without_identity(self):
        inbox = self.inbox()
        server, sent = self.server(inbox.url)
        self.assertEqual(json.loads(sent[-1])['feedback'], 'ready')
        self.assertEqual(inbox.requests, [])
        self.press(server)
        self.assertEqual([json.loads(line).get('feedback') for line in sent[-2:]], ['sending', 'sent'])
        server.handle(dict(action='feedback'))   # already sent
        self.assertEqual(len(inbox.requests), 1)
        path, headers, data = inbox.requests[0]
        self.assertEqual((path, headers['User-Agent']), ('/v1/feedback', 'piano-installer'))
        got = parts(headers, data)
        meta = json.loads(got['meta'])
        self.assertEqual((meta['source'], meta['category'], meta['failed_step'], meta['ram_tier'], meta['storage_tier']),
                         ('installer', 'install', 'assemble', '12GB', '256GB'))
        with tarfile.open(fileobj=io.BytesIO(got['bundle'])) as tar:
            self.assertEqual(tar.getnames(), ['meta.json', 'install.log'])
            self.assertEqual({(m.uid, m.uname, m.mtime) for m in tar}, {(0, '', 0)})
            text = b''.join(tar.extractfile(name).read() for name in tar.getnames()).decode() + got['meta'].decode()
        for secret in SECRETS:
            self.assertNotIn(secret, text)
        self.assertIn('No space left on device', text)

    def test_the_kernel_lines_go_along_without_identity(self):
        inbox = self.inbox()
        server, _ = self.server(inbox.url)
        fault = 'I/O error, dev sda, sector 12345678 op 0x1:(WRITE) flags 0x0 phys_seg 1 prio class 2'
        sense = 'sd 0:0:0:0: [sda] tag#7 Add. Sense: Write error'
        server.probe.channel.run = lambda command, **options: (
            f'321.50\n[  319.1] {sense}\n[  319.2] {fault}\n[  319.3] scsi host0: serialno=77665544aa 02:00:5e:aa:bb:cc zhangsan')   # privacy-scan: ok (made up)
        server.fail('download', OSError(5, 'Input/output error'))
        self.press(server)
        _, headers, data = inbox.requests[0]
        with tarfile.open(fileobj=io.BytesIO(parts(headers, data)['bundle'])) as tar:
            log = tar.extractfile('install.log').read().decode()
        for line in (sense, fault, 'scsi host0'):
            self.assertIn(line, log)
        for secret in SECRETS:
            self.assertNotIn(secret, log)

    def test_a_refusal_a_portal_and_a_redirect_are_failures_that_can_be_tried_again(self):
        for answer in ((503, b'{"ok":false}'), (200, b'<html>Log in</html>'), (302, b'')):
            inbox = self.inbox(*answer)
            server, sent = self.server(inbox.url)
            self.press(server)
            self.assertEqual(json.loads(sent[-1])['feedback'], 'failed')
            self.press(server)
            self.assertEqual([path for path, *_ in inbox.requests], ['/v1/feedback'] * 2)

    def test_no_button_without_an_inbox_or_a_network(self):
        for url, online in ((None, True), ('http://127.0.0.1:1', False)):
            server, sent = self.server(url, online)
            self.assertNotIn('feedback', json.loads(sent[-1]))
            server.handle(dict(action='feedback'))
            self.assertFalse(hasattr(server, 'sender'))

    def test_a_slow_send_keeps_the_clicked_log_and_does_not_block_or_replace_the_next_screen(self):
        inbox = self.inbox()
        server, sent = self.server(inbox.url)
        server.probe.args.serial = 'fakeEspSerial'
        server.report('bare fakeEspSerial')
        started, resume = threading.Event(), threading.Event()
        send = server.send_feedback

        def slow(*args):
            started.set()
            resume.wait(10)
            send(*args)

        server.send_feedback = slow
        server.handle(dict(action='feedback'))
        self.assertTrue(started.wait(2))
        try:
            server.handle(dict(action='feedback'))  # still sending
            server.handle(dict(action='back'))
            server.account.clear()
            server.report('after the click')
            self.assertTrue(server.sender.is_alive())
            self.assertEqual(json.loads(sent[-1])['screen'], 'welcome')
        finally:
            resume.set()
            server.sender.join(10)
        self.assertEqual(json.loads(sent[-1])['screen'], 'welcome')
        self.assertEqual(len(inbox.requests), 1)
        _, headers, data = inbox.requests[0]
        with tarfile.open(fileobj=io.BytesIO(parts(headers, data)['bundle'])) as tar:
            log = tar.extractfile('install.log').read()
        for value in (b'zhangsan', b'after the click', b'fakeEspSerial'):
            self.assertNotIn(value, log)

    def test_unreachable_is_retryable(self):
        server, sent = self.server('http://127.0.0.1:1')
        self.press(server)
        self.assertEqual(json.loads(sent[-1])['feedback'], 'failed')

    def test_a_secret_at_the_end_of_a_value_and_a_log_too_large(self):
        meta, _ = feedback.bundle('', dict(crash_headlines=['wpa psk=hunter22']))
        self.assertEqual(meta['crash_headlines'], ['wpa psk=<REDACTED>'])
        import random
        noise = random.Random(1).randbytes(3 << 20).hex()
        _, archive = feedback.bundle(noise + '\nthe end\n', {})
        self.assertLessEqual(len(archive), feedback.MAX_BUNDLE)
        with tarfile.open(fileobj=io.BytesIO(archive)) as tar:
            self.assertTrue(tar.extractfile('install.log').read().endswith(b'the end\n'))

    def test_the_address_is_https_or_nothing(self):
        for text, value in (('', None), ('http://x.example', None), ('https://x.example/path', None), ('https://x.example\n', 'https://x.example')):
            with mock.patch.object(feedback, 'ENDPOINT', mock.Mock(read_text=lambda text=text: text)):
                self.assertEqual(feedback.endpoint(), value)


if __name__ == '__main__':
    unittest.main()
