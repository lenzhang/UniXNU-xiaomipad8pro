#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""A stand-in for the feedback inbox on 127.0.0.1, for run-feedback-host.sh. inbox.py FILE: writes its address to FILE and, for each
report it takes, one JSON line to FILE.got. /v1/community names a group and puts the question's headers into FILE.asked. /refuse answers 503, /refuse/portal a page, /refuse/redirect a redirect to the real path."""
import email
import email.policy
import http.server
import io
import json
import sys
import tarfile
import time


class Inbox(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        body = self.rfile.read(int(self.headers['Content-Length']))
        if self.path == '/stall/v1/feedback':
            time.sleep(3)
            return
        if self.path != '/v1/feedback':
            status, answer = {'/refuse/v1/feedback': (503, b'{"ok":false,"error":"inbox_full"}'), '/refuse/portal/v1/feedback': (200, b'<html>'),
                              '/refuse/redirect/v1/feedback': (302, b'')}[self.path]
            self.send_response(status)
            if status == 302:
                self.send_header('Location', '/v1/feedback')
        else:
            message = email.message_from_bytes(b'Content-Type: ' + self.headers['Content-Type'].encode() + b'\r\n\r\n' + body, policy=email.policy.default)
            parts = {p.get_param('name', header='content-disposition'): p.get_payload(decode=True) for p in message.iter_parts()}
            with tarfile.open(fileobj=io.BytesIO(parts['bundle'])) as tar:
                got = dict(meta=json.loads(parts['meta']), names=tar.getnames(), agent=self.headers['User-Agent'])
            with open(sys.argv[1] + '.got', 'a') as out:
                out.write(json.dumps(got) + '\n')
            answer = b'{"ok":true}'
            self.send_response(200)
        self.send_header('Content-Length', str(len(answer)))
        self.end_headers()
        self.wfile.write(answer)

    def do_GET(self):
        if self.path.endswith('/v1/community'):
            with open(sys.argv[1] + '.asked', 'a') as out:
                out.write(json.dumps([self.path, dict(self.headers.items())]) + '\n')
            if self.path.startswith('/stall'):
                time.sleep(3)
                return
            status = {'/v1/community': 200, '/refuse/v1/community': 404, '/refuse/redirect/v1/community': 302}[self.path]
            answer = b'{"group":{"kind":"qq","name":"Two","number":"987654321","link":"https://qm.qq.com/q/next"}}'
            self.send_response(status)
            self.send_header('Set-Cookie', 'who=someone')
            if status == 302:
                self.send_header('Location', '/v1/community')
            self.send_header('Content-Length', str(len(answer)))
            self.end_headers()
            self.wfile.write(answer)
            return
        self.do_POST()   # where a followed redirect would arrive

    def log_message(self, *args):
        pass


server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Inbox)
with open(sys.argv[1], 'w') as out:
    out.write(f'http://127.0.0.1:{server.server_port}')
server.serve_forever()
