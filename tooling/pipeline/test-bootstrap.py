#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Local fixtures only. No developer credentials, package downloads or hardware."""
import http.server
import importlib
import json
import os
from pathlib import Path
import re
import runpy
import subprocess
import sys
import tempfile
import threading
import tomllib
import unittest
from unittest import mock
import urllib.error
import urllib.request

import piano_inputs as inputs

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]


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



class Bootstrap(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.setup = importlib.import_module('setup-dev')

    def test_relocated_site_and_existing_private_env(self):
        folder = self.root / "owner's folder"
        folder.mkdir()
        (folder / 'site.toml').write_text('ledgers = "{owner}/ledgers"\n[kit]\nmenu_icons = "{owner}/icons"\n')
        config = self.root / 'config'
        config.mkdir()
        (config / 'env').write_text('untouched')
        site = dict(env={'TEST_PATH': folder}, kernel_env={}, bundle_env={}, kit={'avbtool': 'from-pin'},
                    inputs={'piano-boot.dtb': self.root / 'dtb'})
        self.setup.add_owner(site, str(folder), self.root)
        self.setup.configure(site, config)
        self.assertEqual((config / 'env').read_text(), 'untouched')
        for path in (config / 'build.env', config / 'build-site.toml'):
            self.assertEqual(path.stat().st_mode & 0o777, 0o600)
        data = tomllib.loads((config / 'build-site.toml').read_text())
        self.assertEqual(data['kit'], dict(menu_icons=str(folder / 'icons'), avbtool='from-pin'))
        self.assertEqual(data['inputs']['piano-boot.dtb'], str(self.root / 'dtb'))
        subprocess.run(['bash', '-c', '. "$1/build.env" && test "$TEST_PATH" = "$2" && '
                        'test "$PIANO_PIPELINE_CONFIG" = "$1/build-site.toml"', 'test', config, folder], check=True)

    def test_clean_checkout_through_local_store(self):
        setup = self.setup
        store = self.root / 'store'
        sample = self.root / 'source'
        sample.write_bytes(b'fixture')
        paths = {key: sample for key in ('kernel/ld-classic', 'kernel/reference.macho', 'piano-boot.dtb')}
        for name, products in [('kernel/kdk.tar', ['include']), ('k27-kext-sdk.tar', setup.kernel.KEXT_HEADERS)]:
            tree = paths[name] = self.root / name
            for part in products:
                directory = tree / ('headers' if name.startswith('k27') else '') / part
                directory.mkdir(parents=True)
                (directory / 'test.h').write_text('fixture')
        with self.assertRaises(SystemExit):
            inputs.pack(paths, store, {})
        lock = self.root / 'inputs.lock'
        lock.write_bytes((store / 'inputs.lock').read_bytes())
        inputs.pack(paths, store, json.loads(lock.read_text()))
        with mock.patch.dict(os.environ, HOME=str(self.root), PIANO_OWNER='', PIANO_STORE=str(store),
                             PIANO_DEV_HOME=str(self.root / 'dev')), mock.patch.object(setup, 'LOCK', lock), \
                mock.patch.object(setup, 'developer_tools', return_value={}), mock.patch.object(setup, 'upstreams'), \
                mock.patch.object(setup, 'self_test') as check:
            mask = os.umask(0o077)
            self.addCleanup(os.umask, mask)
            setup.main()
            check.assert_called_once()
            site = tomllib.loads((self.root / '.config/piano/build-site.toml').read_text())
            self.assertEqual(Path(site['inputs']['piano-boot.dtb']).read_bytes(), b'fixture')
            self.assertTrue(Path(site['env']['PIANO_K27_SDK']).is_dir())
            self.assertEqual(site['kernel_env']['LD_CLASSIC_SHA256'], inputs.describe(sample)['sha256'])
            self.assertEqual(site['collection_env']['KC_BASE'], site['kernel_env']['K273_KC'])
            self.assertNotIn('pads', site)
            # A second developer can become the supplier without inheriting
            # anything from the shell of the first developer.
            with mock.patch.dict(os.environ, {}, clear=True):
                next_sources = inputs.sources(self.root / '.config/piano/build-site.toml')
            self.assertEqual(set(next_sources), set(json.loads(inputs.LOCK.read_text())))
            self.assertEqual(next_sources['k27-kext-sdk.tar'], Path(site['env']['PIANO_K27_SDK']))
            check.reset_mock()
            blob = store / inputs.describe(sample)['sha256']
            blob.unlink()
            blob.write_bytes(b'changed')
            with self.assertRaisesRegex(SystemExit, 'SHA-256'):
                setup.main()
            check.assert_not_called()
            self.assertEqual(Path(site['inputs']['piano-boot.dtb']).read_bytes(), b'fixture')

    def test_bridge_respects_selected_tools_on_first_build(self):
        script = HERE.parent / 'metal/nam-ssbo-range/build-env.sh'
        subprocess.run(['/bin/bash', '-eu', '-c', '. "$1"; test "$DEVELOPER_DIR" = selected; test "$LLVM_AS" = assembler; '
                        'test "${CARGO_NET_OFFLINE:-false}" = false; test "$PATH" = cargo/bin:llvm:bin',
                        'test', script], env=dict(DEVELOPER_DIR='selected', LLVM_AS='assembler', LLVM_BIN='llvm',
                                                  CARGO_HOME='cargo', PATH='bin'), check=True)

    def test_local_update_hands_off_only_a_successful_publish(self):
        handoff = runpy.run_path(str(HERE / 'update-local'))['handoff']
        site = mock.Mock(ready=self.root / 'ready', work=self.root)
        with mock.patch.object(subprocess, 'run') as run:
            handoff(site, '123456789abcdef', 'publish', 'signing-key')
            publish, install = (c.args[0] for c in run.call_args_list)
            self.assertEqual(publish[2], site.ready / '123456789')
            self.assertEqual(publish[-2], '--tar')
            self.assertEqual(install, ['sudo', '/usr/local/bin/piano-update', 'install', '--from', publish[-1]])
            run.reset_mock()
            run.side_effect = subprocess.CalledProcessError(1, 'publish')
            with self.assertRaises(subprocess.CalledProcessError):
                handoff(site, '123456789abcdef', 'publish', 'signing-key')
            run.assert_called_once()

    def test_standalone_launcher_clones_main_before_loading_code(self):
        # No tool installs or network. A local git fixture is the configured server.
        tools = self.root / 'bin'
        tools.mkdir()
        sdk = self.root / 'sdk'
        (sdk / 'System/Library/Frameworks/Kernel.framework/Headers').mkdir(parents=True)
        for name, body in {'brew': 'if [ "$1" = --prefix ]; then echo "$HOME"; else echo called > "$HOME/brew-used"; fi',
                           'xcodebuild': 'exit 0', 'xcrun': 'echo "$HOME/sdk"', 'ipsw': 'exit 0',
                           'rustup': 'exit 0'}.items():
            path = tools / name
            path.write_text('#!/bin/sh\n' + body + '\n')
            path.chmod(0o700)
        server, dest = self.root / 'source tree', self.root / 'checkout'
        setup = server / 'tooling/pipeline/setup-dev.py'
        setup.parent.mkdir(parents=True)
        setup.write_text('from pathlib import Path\nPath("launched").touch()\n')
        env = dict(HOME=str(self.root), PIANO_GIT=str(server),
                   PATH=os.pathsep.join([str(tools), str(Path(sys.executable).parent), '/usr/bin', '/bin']))
        for command in (['git', 'init', '-q', '-b', 'main'], ['git', 'add', 'tooling'],
                        ['git', '-c', 'user.name=Fixture', '-c', 'user.email=fixture@example.invalid',
                         'commit', '-qm', 'local bootstrap fixture']):
            subprocess.run(command, cwd=server, env=env, check=True, capture_output=True)
        result = subprocess.run(['bash', HERE / 'bootstrap', dest], env=env, capture_output=True)
        self.assertEqual(result.returncode, 0)
        self.assertNotIn(bytes(server), result.stdout + result.stderr)
        self.assertTrue((dest / 'launched').is_file())
        self.assertTrue((self.root / 'brew-used').is_file())

    def test_upstream_recipes(self):
        with mock.patch.object(self.setup, 'run') as run:
            self.setup.upstreams(self.root)
        fetches = [call.args for call in run.call_args_list if 'fetch' in call.args]
        self.assertEqual([cmd[0] for cmd in fetches], ['translator', 'mesa'])
        for cmd in fetches:
            self.assertRegex(cmd[-1], r'^[a-f0-9]{40}$')
        self.assertIn('rust-src', run.call_args_list[0].args)

    def test_pins_and_documentation_references(self):
        lock = tomllib.loads((ROOT / 'unixnu.lock').read_text())['pin']
        self.assertLessEqual(set(self.setup.UPSTREAM_PINS), set(lock))
        # check-host.sh wants UniXNU and Mu-Silicium-piano; the kernel mirror uses xnu and
        # K27_PLATFORM_SOURCE_ROOT's Arm*/Apple pins, all fetched by bootstrap.
        required = {'UniXNU', 'Mu-Silicium', 'xnu', 'ArmCpu', 'ArmDTPlatform',
                    'libdispatch', 'libplatform', 'AvailabilityVersions'}
        self.assertLessEqual(required, set(self.setup.UPSTREAM_PINS))
        doc = ROOT / 'docs/dev-on-tablet.md'
        text = doc.read_text()
        count = re.search(r'contains (\d+) logical names', text)
        self.assertEqual(int(count[1]), len(json.loads((ROOT / 'pins/inputs.lock').read_text())))
        for target in re.findall(r'\]\(([^)#]+)(?:#[^)]*)?\)', text):
            if '://' not in target:
                self.assertTrue((doc.parent / target).exists(), target)
        for path in re.findall(r'`((?:tooling|scripts)/[^`\s]+)`', text):
            self.assertTrue((ROOT / path).exists(), path)


if __name__ == '__main__':
    unittest.main()
