# SPDX-License-Identifier: GPL-2.0-or-later
"""Stop both packers at the kernel_field boundary and the verifier at its DT hash comparison."""
import hashlib, json, sys, tempfile, unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

root = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(root / 'tooling/persist'))
from test_board_fdt import BASE, MORE, tree, gpu
import common

class Boundary(Exception):
    pass

class Callers(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.work = Path(folder.name)
        self.path = self.work / 'source.dtb'
        self.path.write_bytes(tree([BASE]))
        self.expected = tree([BASE, *MORE])
        self.pins = self.work / 'pins.json'
        self.pins.write_text(json.dumps({'boot_socs': MORE}))
        self.ram = common.ram_images()
        self.ram.MKBOOTIMG = self.path
        self.ram.MKBOOTIMG_SHA256 = common.sha(self.path)
        if hasattr(self.ram, 'board_fdt'):
            patcher = patch.object(self.ram.board_fdt, 'PINS', self.pins)
            patcher.start()
            self.addCleanup(patcher.stop)
        self.ram.kernel_field = self.capture
        block = patch('subprocess.run', side_effect=AssertionError('unexpected command'))
        block.start()
        self.addCleanup(block.stop)

    def capture(self, fd, dtb, work, name):
        self.assertEqual(dtb.read_bytes(), self.expected)
        self.assertEqual(self.path.read_bytes(), tree([BASE]))
        raise Boundary

    def test_ram(self):
        self.ram.uefi_payload = lambda work: None
        with patch.object(sys, 'argv', ['build', '--fd', str(self.path), '--fd-name', 'fixture', '--dtb',
                                        str(self.path), '--out', str(self.work)]), self.assertRaises(Boundary):
            self.ram.main()

    def test_persistent(self):
        boot = common.by_path('boot', root / 'tooling/persist/build-boot.py')
        args = SimpleNamespace(series=4, out=self.work, dtb=self.path, fd=self.path)
        with patch.object(common, 'ram_images', return_value=self.ram), self.assertRaises(Boundary):
            boot.build(args)

    def test_verifier(self):
        v = common.by_path('verify', root / 'tooling/bootimg/verify-ram-images.py')
        record = self.work / 'record.json'
        record.write_text(json.dumps(dict(fd=dict(file='fd', sha256=common.sha(self.path)),
                                          dtb_sha256=hashlib.sha256(self.expected).hexdigest(), images={'test': {}})))
        def check(ok, text):
            self.assertTrue(ok, text)
            if 'boot DTB' in text:
                raise Boundary
        v.header = lambda data: {}
        v.check = check
        with self.assertRaises(Boundary):
            v.verify(SimpleNamespace(build_json=record, fd=self.path, dtb=self.path, reference=self.path))

    def test_gpu(self):
        self.assertEqual(gpu['boot_soc']([618, 1, BASE[0], 2]), BASE[0])
        self.assertEqual(gpu['boot_soc']([618, 1]), 618)

if __name__ == '__main__':
    unittest.main()
