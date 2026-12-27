#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A NEW unit's host path without the maintainer's environment.

The reference units' serials are private: the dev-only release sealer (tooling/release/compose-step36p16.py) reads them from
PIANO_PAD1_SERIAL / PIANO_PAD2_SERIAL, the maintainer's tools from PIANO_SERIAL. A user's unit never needs any of them: its
serial comes from the unit itself (`fastboot devices` / `getvar serialno`) and everything per-unit is derived from that.

This test runs every host step of that path in an empty HOME (no ~/.config/piano), with every PIANO_* variable and
PAD_INSTALL_UNITS removed from the environment, against a fake `fastboot` that answers only `devices` and `getvar` for a made-up
serial (and a fake `adb` with no device). The steps:

  1. probe     tooling/repro/detect-unit.py, no --serial: the serial and getvar come from the fake fastboot.
  2. profile   the unit layout profile (unit_profile.profile_of with that serial), its stock GPT pins recorded from the unit's
               own (synthetic) stock tables.
  3. identity  tooling/identity/gen-unit-identity.py writes ~/.config/piano/<serial>/mac-identity.toml (mode 0600, no value
               printed).
  4. compose   build-gpt-pad2.py --profile (the unit's LUN 0 tables: its ESP and Data pool); pad_install's unit registry
               (PAD_INSTALL_UNITS: the ESP/userland update geometry from the profile); maint-session.py --serial <probed>
               --profile <the profile> abl-check against the fake fastboot (INSTALL.md step 4.1); make-piano-adt.py --hw-serial --unit-identity
               (the unit's ADT; only with the research tree, UNIXNU_RESEARCH, and dtc, as tooling/adt/test-adt-unit-identity.py).

It also checks that compose-step36p16.py stays dev-only: no user document or installer names it. Nothing here touches a
device; the serial is made up and every GUID of the stock tables is synthetic."""
import hashlib
import importlib.util
import json
import os
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

HERE = Path(__file__).resolve().parent
D = HERE.parents[1]
SERIAL = '5ca1ab1e'                       # made up: no real unit's
RESEARCH = os.environ.get('UNIXNU_RESEARCH', '')


def _load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


detect_tests = _load('test_detect_unit', D / 'tooling/repro/test-detect-unit.py')
sku_tests = _load('test_sku_storage', HERE / 'test_sku_storage.py')
BLOCKS = 257933312                        # the 1 TB class (detect-unit's synthetic getvar has its userdata size)
GETVAR = detect_tests.GETVAR.replace('serialno:0123abcd', f'serialno:{SERIAL}') + textwrap.dedent('''\
    (bootloader) partition-size:boot_a: 0x6000000
    (bootloader) slot-successful:a: yes
    (bootloader) slot-retry-count:a: 7
    ''')

FAKE_FASTBOOT = '''#!{python}
# A fake ABL fastboot for one made-up unit: `devices` and `getvar` only; every call is logged, anything else fails.
import sys
args = sys.argv[1:]
with open({log!r}, 'a') as log:
    log.write(' '.join(args) + '\\n')
if args == ['devices']:
    print({serial!r} + '\\tfastboot')
    sys.exit(0)
if args[:2] != ['-s', {serial!r}] or len(args) != 4 or args[2] != 'getvar':
    sys.stderr.write('fake fastboot: refused ' + ' '.join(args) + '\\n')
    sys.exit(1)
text = open({getvar!r}).read()
if args[3] == 'all':
    sys.stderr.write(text + 'all: \\nFinished. Total time: 0.001s\\n')
    sys.exit(0)
for line in text.splitlines():
    key, _, value = line.removeprefix('(bootloader) ').partition(':')
    if key == args[3] or line.removeprefix('(bootloader) ').startswith(args[3] + ':'):
        sys.stderr.write(args[3] + ': ' + line.removeprefix('(bootloader) ')[len(args[3]) + 1:].strip() + '\\nFinished. Total time: 0.001s\\n')
        sys.exit(0)
sys.stderr.write('getvar:' + args[3] + ' FAILED (remote: \\'GetVar Variable Not found\\')\\n')
sys.exit(1)
'''
FAKE_ADB = '''#!{python}
# A fake adb with no device attached.
import sys
if sys.argv[1:] == ['devices']:
    print('List of devices attached')
    sys.exit(0)
sys.exit(1)
'''


class NewUnitWithoutOurEnv(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix='new-unit-')
        root = cls.root = Path(cls.tmp.name)
        cls.home, cls.bin, cls.out = root / 'home', root / 'bin', root / 'out'
        for d in (cls.home, cls.bin, cls.out):
            d.mkdir()
        cls.log = root / 'fastboot.log'
        getvar = root / 'getvar-all.txt'
        getvar.write_text(GETVAR)
        for name, body in (('fastboot', FAKE_FASTBOOT), ('adb', FAKE_ADB)):
            path = cls.bin / name
            path.write_text(body.format(python=sys.executable, log=str(cls.log), serial=SERIAL, getvar=str(getvar)))
            path.chmod(0o755)
        # maint-session's PIANO_TEST_NO_REAL_DEVICE guard runs only binaries beside this marker
        (cls.bin / 'piano-fake-shims').write_text('the fake fastboot/adb of test-new-unit-no-env.py\n')
        # The environment of a user's Mac: no PIANO_* variable at all, no unit registry, an empty HOME.
        cls.env = {k: v for k, v in os.environ.items() if not k.startswith('PIANO_') and k not in ('PAD_INSTALL_UNITS', 'UNIXNU_RESEARCH')}
        cls.env.update(HOME=str(cls.home), PATH=f'{cls.bin}{os.pathsep}{os.environ["PATH"]}', PYTHONDONTWRITEBYTECODE='1')
        cls.unit_dir = cls.home / '.config/piano' / SERIAL
        cls.profile_path = cls.unit_dir / 'unit-profile.json'

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_py(self, *argv, env=None, cwd=D, timeout=300):
        return subprocess.run([sys.executable, '-B', *map(str, argv)], capture_output=True, text=True, timeout=timeout,
                              env=env or self.env, cwd=cwd)

    def test_0_no_maintainer_environment(self):
        for key in ('PIANO_PAD1_SERIAL', 'PIANO_PAD2_SERIAL', 'PIANO_SERIAL', 'PIANO_HW_SERIAL', 'PAD_INSTALL_UNITS'):
            self.assertNotIn(key, self.env)
        self.assertFalse((self.home / '.config/piano/env').exists())

    def test_1_to_4_probe_profile_identity_compose(self):
        # 1. probe: no --serial; the one attached unit and its getvar come from the (fake) fastboot.
        getprop, meminfo, map_file = self.root / 'getprop.txt', self.root / 'meminfo.txt', self.root / 'map.txt'
        getprop.write_text(detect_tests.GETPROP)
        meminfo.write_text(detect_tests.MEMINFO)
        map_file.write_text(detect_tests.stock_map(BLOCKS))
        self.unit_dir.mkdir(parents=True)
        r = self.run_py(D / 'tooling/repro/detect-unit.py', '--getprop', getprop, '--meminfo', meminfo, '--map', map_file,
                        '--out', self.profile_path)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        profile = json.loads(self.profile_path.read_text())
        self.assertEqual((profile['verdict'], profile['serial'], profile['layout_kind'], profile['installable']),
                         ('OK', SERIAL, 'pad2-triple-os', True))
        calls = self.log.read_text().splitlines()
        self.assertIn('devices', calls)
        self.assertIn(f'-s {SERIAL} getvar all', calls)

        # 2. profile: the unit's stock GPT pins come from its own stock tables (here synthetic, uuid5 GUIDs); the loader takes
        # the profile for this serial and no other.
        backup = self.root / 'backup/gpt'
        backup.mkdir(parents=True)
        head, tail = sku_tests.synthetic_stock(BLOCKS, 'new-unit')
        (backup / 'sda-gpt-head.bin').write_bytes(head)
        (backup / 'sda-gpt-tail.bin').write_bytes(tail)
        profile['stock_gpt'] = dict(zip(('head_sha256', 'tail_sha256'), sku_tests.pins_of(head, tail)))
        self.profile_path.write_text(json.dumps(profile, indent=1, sort_keys=True))
        r = self.run_py('-c', textwrap.dedent(f'''\
            import json, sys
            sys.path.insert(0, {str(HERE)!r})
            import unit_profile
            ul = unit_profile.profile_of({str(self.profile_path)!r}, {SERIAL!r})
            print(json.dumps([ul.esp_first, ul.esp_blocks, ul.data_store_lba, list(ul.installable[1]), ul.installable[0]]))
            try:
                unit_profile.profile_of({str(self.profile_path)!r}, '0f0f0f0f')
                print('ANOTHER-SERIAL-ACCEPTED')
            except ValueError:
                pass
            '''))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertNotIn('ANOTHER-SERIAL-ACCEPTED', r.stdout)
        esp_first, esp_blocks, data_store_lba, refused, installable = json.loads(r.stdout.splitlines()[0])
        self.assertEqual((esp_first, data_store_lba, refused, installable),
                         (profile['layout']['esp_first'], profile['layout']['data_store_lba'], [], True))

        # 3. identity: a new Mac identity for this unit, in ~/.config/piano/<serial>/, values never printed.
        identity = self.unit_dir / 'mac-identity.toml'
        r = self.run_py(D / 'tooling/identity/gen-unit-identity.py', identity)
        self.assertEqual((r.returncode, r.stdout.strip(), r.stderr), (0, f'wrote {identity}', ''))
        self.assertEqual(stat.S_IMODE(identity.stat().st_mode), 0o600)
        values = re.findall(r'^\S+ = "([^"]+)"$', identity.read_text(), re.M)
        self.assertEqual(len(values), 5)
        r = self.run_py('-c', f'import sys; sys.path.insert(0, {str(D / "tooling/identity")!r}); import unit_identity; '
                              f'unit_identity.load({str(identity)!r}); print("loaded")')
        self.assertEqual(r.stdout.strip(), 'loaded', r.stderr)

        # 4a. compose the unit's LUN 0 tables (its ESP and Data pool) from its own stock tables and profile.
        gpt_out = self.out / 'gpt'
        r = self.run_py(HERE / 'build-gpt-pad2.py', '--backup-dir', backup, '--profile', self.profile_path, '--out', gpt_out)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        gpt = json.loads((gpt_out / 'pad2-gpt.json').read_text())
        text = json.dumps(gpt)
        self.assertIn('"esp"', text)
        self.assertIn(str(esp_first), text)
        primary, backup_bin = (gpt_out / 'new-primary.bin').read_bytes(), (gpt_out / 'new-backup.bin').read_bytes()

        # 4b. the ESP/userland update geometry: the unit registry record names the profile; esp_lba, esp_mib and the Data span
        # come from it (pad_install.extra_units()).
        registry = self.unit_dir / 'units.json'
        registry.write_text(json.dumps({'new-unit': {
            'serial': SERIAL, 'maint_host': '198.51.100.2', 'ssh_iface': 'en99', 'profile': str(self.profile_path),
            'gpt': [hashlib.sha256(primary).hexdigest(), hashlib.sha256(backup_bin).hexdigest()],
            'ram_run_top': 0xc00000000}}))
        r = self.run_py('-c', textwrap.dedent(f'''\
            import json, sys
            sys.path.insert(0, {str(D / 'tooling/w49-ultimate-installer')!r})
            import pad_install
            u = pad_install.units()['new-unit']
            print(json.dumps([u.serial, u.esp_lba, u.esp_mib, list(u.data_partition), u.layout]))
            '''), env={**self.env, 'PAD_INSTALL_UNITS': str(registry)})
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        serial, esp_lba, esp_mib, data_partition, layout_kind = json.loads(r.stdout.splitlines()[-1])
        self.assertEqual((serial, esp_lba, esp_mib * 1024 * 1024 // 4096, layout_kind), (SERIAL, esp_first, esp_blocks, 'pad2'))

        # 4c. INSTALL.md step 4.1 with the probed serial: a real (getvar only) abl-check against the fake fastboot.
        persist = self.out / 'persistent'
        r = self.run_py(HERE / 'maint-session.py', '--serial', SERIAL, '--profile', self.profile_path, 'abl-check',
                        # harness knobs only (no unit value): the state folder, the fake-tools guard, and the host's Local
                        # Network grant check, which is about this shell, not the unit
                        env={**self.env, 'PIANO_PERSIST_OUT': str(persist), 'PIANO_TEST_NO_REAL_DEVICE': '1',
                             'PIANO_LOCALNET_PREFLIGHT': 'off'})
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        calls = self.log.read_text().splitlines()
        self.assertIn(f'-s {SERIAL} getvar product', calls)
        self.assertTrue(all(c == 'devices' or c.startswith(f'-s {SERIAL} getvar ') for c in calls), calls)

        # 4d. the unit's ADT with its hardware serial and identity (needs the research tree and dtc).
        if not (RESEARCH and shutil.which('dtc') and (Path(RESEARCH) / 'UniXNU/scripts/unixnu/config.py').exists()):
            print('SKIP 4d: no research tree (UNIXNU_RESEARCH) or dtc: the ADT build is not checked here', file=sys.stderr)
            return
        adt = self.out / 'unit.adt'
        r = self.run_py(D / 'tooling/adt/make-piano-adt.py', adt, '--unique-chip-id', '47554e5941480001', '--data', '--trust',
                        '--no-bt-address', '--no-wifi-address', '--identity', 'configs/k273-adt.toml', '--hw-serial', SERIAL,
                        '--unit-identity', identity, env={**self.env, 'UNIXNU_RESEARCH': RESEARCH})
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        blob = adt.read_bytes()
        self.assertIn(SERIAL.encode(), blob)
        self.assertTrue(all(v.encode() in blob for v in values[:1]))
        self.assertFalse(any(v in r.stdout + r.stderr for v in values))

    def test_5_release_sealer_is_dev_only(self):
        # compose-step36p16.py (which needs PIANO_PAD{1,2}_SERIAL) seals the maintainer's reference-unit releases: no user
        # document and no installer may call it (docs/dev-build-paths.md is the s97 path inventory and names every release tool).
        r = subprocess.run(['git', 'grep', '-l', 'compose-step36p16', '--', 'docs', 'README.md', 'tooling/w49-ultimate-installer',
                            'tooling/persist', 'tooling/identity', 'tooling/adt', 'tooling/repro'], env=GIT_ENV,
                           capture_output=True, text=True, cwd=D)
        self.assertEqual([p for p in r.stdout.split()
                          if p not in ('tooling/persist/test-new-unit-no-env.py', 'docs/dev-build-paths.md')], [])


if __name__ == '__main__':
    unittest.main()
