#!/usr/bin/env python3
"""Host test of tooling/metal/turnip_icd_key.py: the Turnip ICD's input key covers every header build-turnip-a830.sh stages into
the ICD's ABI directory, so a change of NativeAdrenoDirectShared.h (Mesa 0032's Direct partition gate) is another key, and the
release check refuses an ICD built before the change. Runs on a copy of the inputs in a temporary tree; builds nothing."""
import importlib.util
import json
import shutil
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
spec = importlib.util.spec_from_file_location('turnip_icd_key', HERE / 'turnip_icd_key.py')
K = importlib.util.module_from_spec(spec)
spec.loader.exec_module(K)
SHARED = 'tooling/metal/turnip-a830/frontend/NativeAdrenoDirectShared.h'
EXTERNAL = dict(mesa_digest='f' * 64, bind_digest='b' * 64, arch='arm64e')


class IcdInputKey(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='icd-key-'))
        self.repo = self.tmp / 'repo'
        for name in K.inputs(REPO):
            (self.repo / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(REPO / name, self.repo / name)
        self.icd = self.tmp / 'libvulkan_freedreno.dylib'
        self.icd.write_bytes(b'icd built from the copied inputs')

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def tree_key(self):
        return K.key(K.inputs(self.repo), EXTERNAL['mesa_digest'], EXTERNAL['bind_digest'], EXTERNAL['arch'])

    def test_staged_headers_are_read_from_the_build_script(self):
        staged = K.staged_headers(REPO)
        self.assertIn(SHARED, staged)
        self.assertIn(K.DEFAULT_ABI, staged)
        self.assertIn('tooling/metal/turnip-a830/NativeAdrenoABICompat.h', staged)
        self.assertIn('tooling/metal/turnip-a830/DroidVMVirtgpuABI.h', staged)
        # Every `put SOURCE "$O/abi/..."` of the script whose source is a repository file (not one the script generated under $O,
        # i.e. the NativeAdrenoABI.h wrapper, which is made from $ABI and the script's own text) is in the key.
        import re
        script = (REPO / K.SCRIPT).read_text()
        sources = [m for m in re.findall(r'^put "([^"]+)" "\$O/abi/', script, re.M) if not m.startswith('$O/')]
        self.assertEqual(len(staged), len(sources), (staged, sources))
        names = set(K.inputs(REPO))
        self.assertIn(K.SCRIPT, names)
        self.assertEqual(sum(name.endswith('.patch') for name in names),
                         len(list((REPO / 'tooling/metal/turnip-a830/mesa').glob('*.patch'))))

    def test_a_header_change_is_another_key(self):
        before = self.tree_key()
        self.assertEqual(before, self.tree_key(), 'the key is stable for unchanged inputs')
        header = self.repo / SHARED
        header.write_text(header.read_text().replace('#define PIANO_DIRECT_DEFAULT_COMPUTE 1', '#define PIANO_DIRECT_DEFAULT_COMPUTE 0')
                          if '#define PIANO_DIRECT_DEFAULT_COMPUTE 1' in header.read_text() else header.read_text() + '\n// changed\n')
        self.assertNotEqual(before, self.tree_key())

    def test_every_staged_header_and_patch_moves_the_key(self):
        before = self.tree_key()
        for name in [*K.staged_headers(self.repo), sorted(n for n in K.inputs(self.repo) if n.endswith('.patch'))[0], K.SCRIPT]:
            path = self.repo / name
            original = path.read_bytes()
            path.write_bytes(original + b'\n')
            self.assertNotEqual(before, self.tree_key(), name)
            path.write_bytes(original)
        self.assertEqual(before, self.tree_key())

    def test_external_inputs_move_the_key(self):
        tree = K.inputs(self.repo)
        base = K.key(tree, **{'mesa_digest': 'f' * 64, 'bind_digest': 'b' * 64, 'arch': 'arm64e'})
        self.assertNotEqual(base, K.key(tree, 'e' * 64, 'b' * 64, 'arm64e'))
        self.assertNotEqual(base, K.key(tree, 'f' * 64, 'c' * 64, 'arm64e'))
        self.assertNotEqual(base, K.key(tree, 'f' * 64, 'b' * 64, 'arm64'))

    def test_release_check_accepts_the_matching_build(self):
        saved = K.record(self.repo, icd=self.icd, **EXTERNAL)
        path = self.tmp / K.RECORD_NAME
        path.write_text(json.dumps(saved))
        out = K.release_check(self.repo, path, self.icd)
        self.assertEqual(out['icd_key'], saved['key'])
        self.assertIn(SHARED, out['icd_inputs'])

    def test_release_check_refuses_a_stale_icd_after_a_header_change(self):
        path = self.tmp / K.RECORD_NAME
        path.write_text(json.dumps(K.record(self.repo, icd=self.icd, **EXTERNAL)))
        header = self.repo / SHARED
        header.write_text(header.read_text() + '\n// the Direct default changed\n')
        with self.assertRaises(SystemExit) as caught:
            K.release_check(self.repo, path, self.icd)
        self.assertIn('NativeAdrenoDirectShared.h', str(caught.exception))
        self.assertIn('rebuild the Turnip ICD', str(caught.exception))

    def test_release_check_refuses_another_icd_and_a_missing_record(self):
        path = self.tmp / K.RECORD_NAME
        path.write_text(json.dumps(K.record(self.repo, icd=self.icd, **EXTERNAL)))
        other = self.tmp / 'other.dylib'
        other.write_bytes(b'an ICD from another build')
        with self.assertRaises(SystemExit) as caught:
            K.release_check(self.repo, path, other)
        self.assertIn('is not the recorded build', str(caught.exception))
        with self.assertRaises(SystemExit) as caught:
            K.release_check(self.repo, self.tmp / 'missing.json', self.icd)
        self.assertIn('no ICD input record', str(caught.exception))

    def test_cli_write_and_check(self):
        path = self.tmp / 'record.json'
        argv = ['write', str(path), '--repo', str(self.repo), '--icd', str(self.icd), '--mesa-digest', 'f' * 64,
                '--bind-digest', 'b' * 64, '--arch', 'arm64e']
        self.assertEqual(K.main(argv), 0)
        self.assertEqual(K.main(['check', str(path), '--repo', str(self.repo), '--icd', str(self.icd)]), 0)
        (self.repo / SHARED).write_text((self.repo / SHARED).read_text() + '\n')
        self.assertEqual(K.main(['check', str(path), '--repo', str(self.repo), '--icd', str(self.icd)]), 1)


if __name__ == '__main__':
    unittest.main(verbosity=1)
