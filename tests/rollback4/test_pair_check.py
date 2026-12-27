#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""stage.py --check-rollback on a synthetic kit: the unit's real pair, the rollback pair and the new pair (W-259, W-232)."""
import contextlib
import io
import json
import shutil
import sys
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).parent))
from support import D, ScratchTest, by_path, fixtures, stage  # noqa: E402

payload = by_path('payload_fixtures', D / 'tooling/persist/test_payload_update.py')
UNIT, HASH = 'pad1', b'\x22' * 20
SCANOUT = b'native-adreno-scanout\0'


class PairCheck(ScratchTest):
    def setUp(self):
        super().setUp()
        self.artifacts = payload.TestProjectPair.artifacts
        self.kit = self.tmp / 'kit/inst-s36p99'
        self.store = self.tmp / 'store'
        self.store.mkdir()
        self.persist = self.kit / 'persist' / UNIT
        self.persist.mkdir(parents=True)
        self.trust = fixtures.trust_cache([[HASH]])
        old, new = self.pair('old', 6), self.pair('new', 7)
        back = self.kit / 'rollback-userland' / UNIT
        shutil.copytree(old['live'], back)
        shutil.copytree(new['live'], self.kit.parent / 'ul-s36p99/live')
        boot = fixtures.write(self.persist / 'boot-signed.img', b'boot')
        for name, pair in (('old', old), ('new', new)):
            shutil.copy2(pair['esp'], self.persist / f'esp-{name}.img')
            self.record(name)
        fixtures.write(self.persist / 'boot-v12-new.json', json.dumps({'images': {'boot.img': {'sha256': 'a'}}, 'status': 'built'}))
        rollback = {'image': 'esp-old.img', 'sha256': self.digest('old')}
        self.pins = {'live_predecessors': {'15': 'f' * 64, '98': old['stage']}, 'pads': {UNIT: {
            'new': self.digest('new'), 'rollback': rollback,
            'rollback_boot': {'boot_a': boot.name, 'esp': rollback['image'], 'sha256': stage.sha(b'boot')},
            'live_esps': {'15': {'image': 'esp-15.img', 'sha256': 'e' * 64}, '98': rollback},
            'userland_rollback': {p.name: stage.sha(p.read_bytes()) for p in back.iterdir()}}}}
        self.stages = {'old': old['stage'], 'new': new['stage']}
        self.save()
        self.ledger('old')

    def digest(self, name):
        return stage.common.sha(self.persist / f'esp-{name}.img')

    def record(self, name, folder=None, **changes):
        doc = {'image': f'esp-{name}.img', 'sha256': self.digest(name), 'files': {'EFI/a': '1'}, 'trust': {'sha256': stage.sha(self.trust)},
               'adt': {'path': f'/builds/{folder}/kernel.macho.adt', 'sha256': 'b'}, 'step36': {'fsck': [f'** /builds/{folder}/x.img']}, **changes}
        return fixtures.write((self.persist if folder is None else self.store) / f'esp-{name}.json', json.dumps(doc))

    def ledger(self, name, sha=None):
        fixtures.write(self.store / 'installed.json', json.dumps({'image': f'esp-{name}.img', 'sha256': sha or self.digest(name)}))

    def save(self):
        fixtures.write(self.kit / 'pins.json', json.dumps(self.pins))

    def pair(self, name, abi, *, scanout=True):
        esp, bundle = self.artifacts(self, name, abi)
        image = payload.pu.Fat32Image(esp)
        kernel = 'EFI/UniXNU/Payloads/kernel.macho'
        image.replace_file(kernel + '.trustcache', self.trust)
        if not scanout:
            data = stage.common.fat32_read(esp)['files'][kernel]
            image.replace_file(kernel, data.replace(SCANOUT, b''))
        image.flush()
        files = [(p.relative_to(bundle).as_posix(), p.read_bytes(), '0755' if p.stat().st_mode & 0o100 else '0644')
                 for p in sorted(bundle.rglob('*')) if p.is_file() and '_CodeSignature' not in p.parts]
        rows = [({'unit': 'gpu', 'name': inside, 'kind': 'file', 'mode': mode, 'owner': 'root:wheel', 'on': True, 'sha256': stage.sha(data),
                  'staged': f'files/gpu/{inside}', 'dest': f'{stage.GPU_APP_LIBRARY}/{stage.GPU_APP_DIR}/{bundle.name}/{inside}'}, data)
                for inside, data, mode in files]
        tree = stage.staging_tree({}, rows)
        live = self.tmp / f'{name}-live'
        fixtures.write(live / 'userland-update.tar', stage.deterministic_tar(tree, 'userland'))
        fixtures.write(live / 'kernel.macho.trustcache', self.trust)
        return {'esp': esp, 'live': live, 'stage': stage.sha(tree['SHA256SUMS'][0])}

    def check(self, *found, live=None):
        """Every string of FOUND in the refusal, or a pass without one."""
        before = {p: (p.stat().st_mtime_ns, p.stat().st_size) for p in self.tmp.rglob('*')}
        argv = ['stage.py', '--check-rollback', self.kit, '--unit', UNIT, '--store', self.store, *(['--live-sums', live] if live else [])]
        output, message = io.StringIO(), ''
        with patch.object(sys, 'argv', [str(a) for a in argv]), contextlib.redirect_stdout(output):
            try:
                stage.main()
            except SystemExit as error:
                message = str(error)
        self.assertEqual({p: (p.stat().st_mtime_ns, p.stat().st_size) for p in self.tmp.rglob('*')}, before, 'the check wrote something')
        if not found:
            self.assertEqual(message, '')
            self.assertIn(f'PASS, returns to stage {self.stages["old"][:16]}', output.getvalue())
        for text in found:
            self.assertIn(text, message)

    def test_matching_pair(self):
        self.check()
        self.check(live=self.stages['old'])
        self.check(live=self.stages['new'])   # the userland half is in place already
        self.ledger('new')                    # an install cut after its ESP write
        self.check()

    def test_a_record_built_elsewhere_is_the_same_record(self):
        self.record('old', 'another/worktree', note='kept by hand')
        shutil.copy2(self.persist / 'esp-old.img', self.store)
        self.check()

    def test_a_record_or_image_with_other_facts_is_not(self):
        self.record('old', 'w', sha256='c' * 64)
        self.check('esp-old.json: the kept record describes another image (sha256)')
        self.record('old', 'w', files={'EFI/a': '2'})
        self.check('another image (files)')
        self.record('old', 'w', trust=None)
        self.check('another image (trust)')
        (self.store / 'esp-old.json').write_text('{}')
        self.check('no image digest to compare')
        (self.store / 'esp-old.json').unlink()
        fixtures.write(self.store / 'esp-old.img', b'short')
        fixtures.write(self.store / 'boot-v12-new.json', json.dumps({'images': {'boot.img': {'sha256': 'b'}}}))
        self.check('esp-old.img: the kept image has other bytes', 'boot-v12-new.json: the kept record')

    def test_stale_rollback(self):
        self.ledger('newer', 'd' * 64)
        self.check('stale rollback: the unit runs esp-newer.img')
        self.ledger('15', 'e' * 64)   # the pinned base ESP: the kit would return the unit to another one
        self.check('stale rollback')
        self.ledger('old')
        self.check('stale rollback: the unit runs stage 9999', live='9' * 64)
        self.pins['live_predecessors']['98'] = '8' * 64
        self.save()
        self.check('the kit was made for a unit on stage 8888')

    def test_a_missing_or_changed_part(self):
        (self.kit / 'rollback-userland' / UNIT / 'kernel.macho.trustcache').write_bytes(fixtures.trust_cache([[HASH, b'\x33' * 20]]))
        self.check('userland rollback kernel.macho.trustcache', '1 CDHash(es) of its userland are not in the trust cache')
        self.pins['pads'][UNIT]['rollback_boot'].update(esp='esp-15.img', sha256='0' * 64)
        self.save()
        self.check('the rollback boot_a belongs to esp-15.img', 'not the pinned rollback boot_a')
        (self.persist / 'esp-old.img').unlink()
        self.check('cannot compare (FileNotFoundError')
        (self.store / 'installed.json').unlink()
        self.check('cannot compare (FileNotFoundError')

    def test_mixed_generations(self):
        newer = self.kit.parent / 'ul-s36p99/live'
        archive = self.kit / 'rollback-userland' / UNIT
        shutil.copy2(newer / 'userland-update.tar', archive)
        self.pins['pads'][UNIT]['userland_rollback']['userland-update.tar'] = stage.sha((archive / 'userland-update.tar').read_bytes())
        self.save()
        self.check('previous pair: the userland has no NativeAdrenoMetal6.bundle', live=self.stages['new'])

    def test_a_rollback_kernel_without_scanout(self):
        old = self.pair('dark', 6, scanout=False)
        shutil.copy2(old['esp'], self.persist / 'esp-old.img')
        self.record('old')
        pad = self.pins['pads'][UNIT]
        pad['rollback']['sha256'] = pad['live_esps']['98']['sha256'] = self.digest('old')
        self.save()
        self.ledger('old')
        self.check('previous pair: A830 SCANOUT MISMATCH')


if __name__ == '__main__':
    unittest.main()
