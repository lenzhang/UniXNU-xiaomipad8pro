#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A piece of an update over a Wi-Fi that drops: updater.Server against the real serve, whose connections close early."""
import hashlib
import io
import os
import sys
import tempfile
import threading
import unittest
from importlib.machinery import SourceFileLoader
from importlib.util import module_from_spec, spec_from_loader
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve()
sys.path.insert(0, str(HERE.parents[1]))
import updater  # noqa: E402

serve = module_from_spec(spec := spec_from_loader('serve', SourceFileLoader('serve', str(HERE.parents[2] / 'pipeline/serve'))))
spec.loader.exec_module(serve)


class Dropping(serve.Handler):
    """serve's handler over a link that is lost after EACH bytes of a body."""
    def do_GET(self):
        self.server.asked.append(self.headers.get('Range'))
        if not self.server.ranges:
            del self.headers['Range']
        with mock.patch.object(serve.shutil, 'copyfileobj', self.part):
            super().do_GET()

    def part(self, source, out, length=0):
        if not self.server.drops:
            return out.write(source.read())
        self.server.drops -= 1
        out.write(source.read(self.server.each))
        self.close_connection = True

    def log_request(self, *args):
        pass


class Drops(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        store = Path(self.tmp.name)
        self.data = os.urandom(1 << 20)
        self.piece = dict(sha256=hashlib.sha256(self.data).hexdigest(), bytes=len(self.data))
        (store / 'blobs').mkdir()
        (store / 'blobs' / self.piece['sha256']).write_bytes(self.data)
        self.server = serve.make_server(store, 0, '127.0.0.1')
        self.server.RequestHandlerClass = Dropping
        self.server.asked, self.server.each, self.server.drops, self.server.ranges = [], 300000, 0, True
        threading.Thread(target=self.server.serve_forever, kwargs=dict(poll_interval=0.01), daemon=True).start()
        self.addCleanup(self.server.server_close)
        self.addCleanup(self.server.shutdown)
        self.source = updater.Server(f'http://127.0.0.1:{self.server.server_port}/{self.server.token}/pad1')
        waits = mock.patch.object(updater.time, 'sleep')
        self.waits = waits.start()
        self.addCleanup(waits.stop)

    def fetch(self):
        out, shown = io.BytesIO(), []
        with self.source.blob(self.piece['sha256']) as reader:
            updater.copy(reader, out, self.piece, shown.append)
        self.assertEqual(out.getvalue(), self.data)
        self.assertEqual(sum(shown), len(self.data))   # what the screen counted

    def test_a_lost_connection_goes_on_where_it_stopped(self):
        self.server.drops = 3
        self.fetch()
        self.assertEqual(self.server.asked, [None, 'bytes=300000-', 'bytes=600000-', 'bytes=900000-'])

    def test_a_server_that_sends_the_whole_file_again(self):
        self.server.drops, self.server.ranges, self.server.each = 1, False, 700000
        self.fetch()

    def test_a_server_that_is_gone_ends_with_what_is_missing(self):
        self.server.drops, self.server.each = 10 ** 6, 0
        with self.assertRaisesRegex(updater.Bad, 'after 0 of 1048576 bytes'):
            self.fetch()
        self.assertEqual(self.waits.call_count, updater.Stream.TRIES - 1)


if __name__ == '__main__':
    unittest.main()
