#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tests/build/test_build_cache.py.
"""The cache of built products (product_cache.py)."""
import fcntl
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / 'tooling/build/support'))
import product_cache  # noqa: E402


class ProductCacheTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)

    def test_resolve_is_always_inputs_products(self):
        inputs = self.root / 'inputs'
        inputs.mkdir()
        self.assertEqual(product_cache.resolve(inputs), (inputs / 'products').resolve())

    def test_store_restore_isolation_hardlinks_and_corruption_eviction(self):
        cache = self.root / 'cache'
        src = self.root / 'src'
        (src / 'tree/sub').mkdir(parents=True)
        (src / 'tree/sub/tool').write_bytes(b'binary')
        (src / 'tree/sub/tool').chmod(0o755)
        (src / 'tree/link').symlink_to('sub/tool')
        (src / 'tree/dirlink').symlink_to('sub')
        (src / 'tree/dangling').symlink_to('does/not/exist')
        big = src / 'big.img'
        with big.open('wb') as stream:
            stream.write(b'head')
            stream.seek(8 * 1024 * 1024)
            stream.write(b'tail')
        items = [('tree', src / 'tree'), ('big.img', big)]
        key = 'a' * 64
        self.assertTrue(product_cache.store_tree(
            cache, 'sample', key, items, metadata={'tag': 1},
            hardlink_items=('big.img',), sparse_items=('big.img',), private=True,
        ))
        # Second store for the same key is a no-op.
        self.assertTrue(product_cache.store_tree(
            cache, 'sample', key, items, metadata={'tag': 2}, hardlink_items=('big.img',), private=True,
        ))
        # Hardlinked cached artifact is read-only.
        self.assertEqual(big.stat().st_mode & 0o777, 0o400)
        with self.assertRaises(PermissionError):
            big.open('r+b')

        dst = self.root / 'dst'
        meta = product_cache.restore_tree(
            cache, 'sample', key, [('tree', dst / 'tree'), ('big.img', dst / 'big.img')],
            hardlink_items=('big.img',), sparse_items=('big.img',), private=True,
        )
        self.assertEqual(meta, {'tag': 1})
        self.assertEqual((dst / 'big.img').stat().st_ino, big.stat().st_ino)
        self.assertEqual(os.readlink(dst / 'tree/link'), 'sub/tool')
        self.assertEqual(os.readlink(dst / 'tree/dirlink'), 'sub')
        self.assertEqual(os.readlink(dst / 'tree/dangling'), 'does/not/exist')
        self.assertTrue((dst / 'tree/sub/tool').stat().st_mode & 0o100)
        # Copied files are independent and writable: mutating the restored copy must not affect the cache.
        self.assertNotEqual((dst / 'tree/sub/tool').stat().st_ino, (cache / 'sample' / key / 'tree/sub/tool').stat().st_ino)
        (dst / 'tree/sub/tool').write_bytes(b'mutated')
        self.assertEqual((cache / 'sample' / key / 'tree/sub/tool').read_bytes(), b'binary')

        # Corrupt entry (missing payload file with .complete still present): restore misses AND deletes it,
        # allowing a subsequent store_tree to republish cleanly instead of staying a miss forever.
        entry = cache / 'sample' / key
        (entry / 'tree/sub/tool').unlink()
        self.assertIsNone(product_cache.restore_tree(cache, 'sample', key, [('tree', dst / 't2'), ('big.img', dst / 'b2')]))
        self.assertFalse(entry.exists())
        self.assertTrue(product_cache.store_tree(cache, 'sample', key, items, metadata={'tag': 3}, private=True))
        self.assertEqual(product_cache.restore_tree(cache, 'sample', key, [('big.img', dst / 'b3')], private=True), {'tag': 3})

        # Existing entry without .complete must not make a later store_tree raise; it is replaced cleanly.
        (entry / '.complete').unlink()
        self.assertTrue(product_cache.store_tree(cache, 'sample', key, items, metadata={'tag': 4}, private=True))
        self.assertEqual(product_cache.restore_tree(cache, 'sample', key, [('big.img', dst / 'b4')], private=True), {'tag': 4})

    def test_store_tree_is_best_effort_on_oserror(self):
        cache = self.root / 'ro-cache'
        cache.mkdir()
        src = self.root / 'file.bin'
        src.write_bytes(b'payload')
        key = 'b' * 64
        # Unwritable cache root: returns False, does not raise.
        cache.chmod(0o500)
        self.addCleanup(lambda: cache.chmod(0o700))
        self.assertFalse(product_cache.store_tree(cache, 'sample', key, [('file.bin', src)]))
        # Simulated ENOSPC during copy: returns False and leaves no .tmp-* behind.
        cache.chmod(0o700)
        with patch.object(product_cache.shutil, 'copyfile', side_effect=OSError(28, 'No space left on device')):
            self.assertFalse(product_cache.store_tree(cache, 'sample', key, [('file.bin', src)]))
        self.assertFalse(list((cache / 'sample').glob('.tmp-*')))

    def test_prune_keeps_newest_two_per_category_and_cleans_stale_tmp(self):
        cache = self.root / 'cache'
        src = self.root / 'item.bin'
        src.write_bytes(b'x')

        def put(cat, k, mtime):
            self.assertTrue(product_cache.store_tree(cache, cat, k, [('item.bin', src)]))
            os.utime(cache / cat / k / '.complete', (mtime, mtime))

        k1, k2, k3 = '1' * 64, '2' * 64, '3' * 64
        # Flat category: k1 oldest, k2 middle, k3 newest -> touching k1 via restore_tree makes k1 newest!
        put('root', k1, 1000)
        put('root', k2, 2000)
        put('root', k3, 3000)
        self.assertIsNotNone(product_cache.restore_tree(cache, 'root', k1, [('item.bin', self.root / 'hit.bin')]))
        # Nested categories under drivers/ must be pruned per leaf category, never deleting sibling driver categories.
        put('drivers/gpu', k1, 1000)
        put('drivers/gpu', k2, 2000)
        put('drivers/gpu', k3, 3000)
        put('drivers/thermal', k1, 1000)
        put('drivers/thermal', k2, 2000)
        put('drivers/thermal', k3, 3000)
        # Incomplete entry (no .complete) and dead .tmp-* dir should be removed; flock-held .tmp-* must survive.
        incomplete = cache / 'root' / ('4' * 64)
        incomplete.mkdir(parents=True)
        dead_tmp = cache / 'root' / '.tmp-dead-1234'
        dead_tmp.mkdir(parents=True)
        live_tmp = cache / 'root' / '.tmp-live-5678'
        live_tmp.mkdir(parents=True)
        fd = os.open(live_tmp, os.O_RDONLY)
        self.addCleanup(os.close, fd)
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)

        product_cache.prune(cache, keep=2)

        # In root: k1 (touched by hit) and k3 (newest) survive; k2, incomplete, and dead_tmp are gone; live_tmp stays.
        self.assertTrue((cache / 'root' / k1).is_dir())
        self.assertTrue((cache / 'root' / k3).is_dir())
        self.assertFalse((cache / 'root' / k2).exists())
        self.assertFalse(incomplete.exists())
        self.assertFalse(dead_tmp.exists())
        self.assertTrue(live_tmp.is_dir())
        # Both nested driver categories kept their own 2 newest entries.
        self.assertEqual(sorted(p.name for p in (cache / 'drivers/gpu').iterdir()), [k2, k3])
        self.assertEqual(sorted(p.name for p in (cache / 'drivers/thermal').iterdir()), [k2, k3])


if __name__ == '__main__':
    unittest.main()
