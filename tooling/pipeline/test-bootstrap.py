#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Local fixtures only. No developer credentials, package downloads or hardware."""
import http.server
import json
import os
from pathlib import Path
import runpy
import tempfile
import threading
import unittest
import urllib.error
import urllib.request

import piano_inputs as inputs

HERE = Path(__file__).resolve().parent


class Store(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.store = self.root / 'store with spaces'
        self.dest = self.root / 'elsewhere'
        self.source = self.root / 'original'
        self.source.write_bytes(b'sample')
        self.pins = {'kernel/ld-classic': inputs.describe(self.source)}
        inputs.pack({'kernel/ld-classic': self.source}, self.store, self.pins)
        self.blob = self.store / self.pins['kernel/ld-classic']['sha256']

    def test_local(self):
        inputs.fetch(str(self.store), self.dest, self.pins)
        output = self.dest / 'kernel/ld-classic'
        self.assertEqual(output.read_bytes(), b'sample')
        self.assertTrue(os.access(output, os.X_OK))

    def test_corrupt_content_and_forged_store_lock(self):
        self.blob.unlink()
        self.blob.write_bytes(b'tamper')
        (self.store / 'inputs.lock').write_text(json.dumps({'kernel/ld-classic': inputs.describe(self.blob)}))
        with self.assertRaisesRegex(SystemExit, 'SHA-256'):
            inputs.fetch(str(self.store), self.dest, self.pins)
        self.assertFalse(self.dest.exists())

    def test_size(self):
        self.pins['kernel/ld-classic']['size'] += 1
        with self.assertRaisesRegex(SystemExit, 'size'):
            inputs.fetch(str(self.store), self.dest, self.pins)
        self.assertFalse(self.dest.exists())

    def test_repack_keeps_pinned_blob(self):
        self.source.write_bytes(b'wrong')
        with self.assertRaisesRegex(SystemExit, 'differ'):
            inputs.pack({'kernel/ld-classic': self.source}, self.store, self.pins)
        self.assertEqual(self.blob.read_bytes(), b'sample')

    def test_portable_tree(self):
        root = self.root / 'headers'
        root.mkdir()
        (root / 'input.h').symlink_to(self.source)
        paths = {'sdk.tar': root}
        with self.assertRaisesRegex(SystemExit, 'differ'):
            inputs.pack(paths, self.store, {})
        pins = json.loads((self.store / 'inputs.lock').read_text())
        (root / 'input.h').unlink()
        (root / 'input.h').write_bytes(b'sample')
        inputs.pack(paths, self.store, pins)
        inputs.fetch(str(self.store), self.dest, pins)
        self.assertEqual((self.dest / 'sdk/input.h').read_bytes(), b'sample')
        self.assertFalse((self.dest / 'sdk/input.h').is_symlink())

    def test_http_read_only(self):
        handler = runpy.run_path(str(HERE / 'inputs-serve'))['Handler']
        with http.server.HTTPServer(('127.0.0.1', 0), handler) as server:
            server.store, server.digests = self.store, {self.blob.name}
            thread = threading.Thread(target=server.serve_forever)
            thread.start()
            url = f'http://127.0.0.1:{server.server_port}'
            try:
                inputs.fetch(url, self.dest, self.pins)
                self.assertEqual((self.dest / 'kernel/ld-classic').read_bytes(), b'sample')
                for name in ('/', '/inputs.lock', '/../original'):
                    with self.assertRaises(urllib.error.HTTPError) as error:
                        urllib.request.urlopen(url + name)
                    self.assertEqual(error.exception.code, 404)
                with self.assertRaises(urllib.error.HTTPError) as error:
                    urllib.request.urlopen(url + '/' + self.blob.name, data=b'bad')
                self.assertEqual(error.exception.code, 501)
            finally:
                server.shutdown()
                thread.join()


if __name__ == '__main__':
    unittest.main()
