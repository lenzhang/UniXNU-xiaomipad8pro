#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host test of a unit's Mac identity (docs/identity.md section 10): tooling/identity/gen-unit-identity.py's file (its
values' formats, mode 0600, an existing file never overwritten, "wrote OUT" and nothing else), make-piano-adt.py
--unit-identity (the root serial-number and mlb-serial-number, /chosen piano-unit-rom and unique-chip-id; 10- and 11-character serials; a
malformed value refused without it), no flag (no new property, and the same bytes as the script before the feature), and
the daily build's plumbing (tooling/k27/build-native-image.sh unit_identity_file). The ADT builds need the research tree
(dtc, the UniXNU generator), like test-adt-hw-serial.py; the rest runs without it. Every value here is an obvious fake, and
no value is printed, not even by a failing check."""
import importlib.util
import os
import re
import shutil
import stat
import string
import subprocess
import sys
import tempfile
import tomllib
from pathlib import Path

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

DEVICE = Path(__file__).resolve().parents[2]
TOOLS, IDENTITY = DEVICE / 'tooling/adt', DEVICE / 'tooling/identity'
BUILD = DEVICE / 'tooling/k27/build-native-image.sh'
RESEARCH = Path(os.environ.get('UNIXNU_RESEARCH', Path.home() / 'Downloads/XiaomiPad8Pro-Ubuntu/unixnu-research'))
sys.path.insert(0, str(IDENTITY))
import unit_identity  # noqa: E402

spec = importlib.util.spec_from_file_location('adt_dump', TOOLS / 'adt-dump.py')
adt_dump = importlib.util.module_from_spec(spec)
spec.loader.exec_module(adt_dump)
parse_tree = adt_dump.parse_tree   # adt-dump.py's own parser
failures = []

FAKE = {'serial-number': 'TESTSERIAL0', 'mlb-serial-number': 'TESTMLB000000000A',
        'platform-uuid': '00000000-0000-4000-8000-000000000001', 'rom': '0c0d0e0f1000'}
FAKE_CHIP = '0123456789abcdef'
# A value that breaks one rule per key.
BAD = {'serial-number': ('TESTSERIA', 'TESTSERIAL01', 'TESTSERIA-L', 'TESTSERIAé'),
       'mlb-serial-number': ('TESTMLB000000', 'TESTMLB000000000', 'TESTMLB000000000AB', 'TESTMLB-000000000A'),
       'platform-uuid': ('00000000-0000-4000-8000-0000000000', 'not-a-uuid', '00000000-0000-4000-8000-00000000ZZZZ'),
       'rom': ('0c0d0e0f10', '0c0d0e0f100000', '0c0d0e0f100g', '0e0d0e0f1000', '0d0d0e0f1000')}   # short, long, not hex, locally administered, multicast
HW_SERIAL = 'a1b2c3d4'   # a fake unit's ABL serial for the plumbing (never a real unit's)
CHIP = ('--unique-chip-id', '47554e5941480001')


def check(ok, what):
    print(('  ok    ' if ok else '  FAIL  ') + what)
    if not ok:
        failures.append(what)


def clean_env(**more):
    """The environment without PIANO_* variables (the research tree named), plus more."""
    return {**{k: v for k, v in os.environ.items() if not k.startswith('PIANO_')}, 'UNIXNU_RESEARCH': str(RESEARCH), **more}


def research_ready():
    return bool(shutil.which('dtc')) and (RESEARCH / 'UniXNU/scripts/unixnu/config.py').exists() and \
        (RESEARCH / 'UniXNU-sm8750-common/dts').exists()


def text_of(**changes):
    """An identity file's text: FAKE with CHANGES (a non-string value too; unique-chip-id only when it is one)."""
    return ''.join(f'{key} = "{value}"\n' for key, value in {**FAKE, **changes}.items())


def refused(message, what, *values):
    """The refusal MESSAGE names WHAT and carries none of VALUES."""
    check(what in message and not any(value and value in message for value in values), f'refused: {what}, the value not echoed')


def formats():
    print('== the identity file\'s formats (tooling/identity/unit_identity.py)')
    try:
        loaded = unit_identity.parse(text_of(), 'identity.toml')
    except ValueError:
        loaded = None
    check(loaded == FAKE, 'a file from before unique-chip-id loads unchanged: its unit keeps the build\'s')
    try:
        loaded = unit_identity.parse(text_of(**{'unique-chip-id': FAKE_CHIP}), 'identity.toml')
    except ValueError:
        loaded = None
    check(loaded == {**FAKE, 'unique-chip-id': FAKE_CHIP}, 'the five values of a new unit\'s file load unchanged')
    for value in ('0' * 16, FAKE_CHIP[:-1], FAKE_CHIP + '0', FAKE_CHIP[:-1] + 'g'):
        try:
            unit_identity.parse(text_of(**{'unique-chip-id': value}), 'identity.toml')
        except ValueError as error:
            refused(str(error), 'unique-chip-id', value)
            continue
        check(False, 'refused: unique-chip-id')
    check(unit_identity.serial_ok('testserial0') and unit_identity.serial_ok('TESTSERIAL'), 'a serial is 10 or 11 letters and digits, either case')
    # make-piano-adt.py repeats the serial rule so that a tree may stage it alone: the two must agree.
    rule = re.search(r"^SERIAL_NUMBER = re\.compile\(r?'(.+?)'\)", (TOOLS / 'make-piano-adt.py').read_text(), re.M)
    for value in ('TESTSERIAL', 'TESTSERIAL0', 'testserial0', *BAD['serial-number']):
        check(rule is not None and bool(re.fullmatch(rule.group(1), value)) == unit_identity.serial_ok(value),
              f'make-piano-adt.py --serial-number and the file agree on a serial of {len(value)} characters')
    for key, bad_values in BAD.items():
        for value in bad_values:
            try:
                unit_identity.parse(text_of(**{key: value}), 'identity.toml')
            except ValueError as error:
                refused(str(error), key, value)
                continue
            check(False, f'refused: {key}')
    try:
        unit_identity.parse(text_of(**{'serial-number': 12}), 'identity.toml')
    except ValueError as error:
        refused(str(error), 'serial-number')
    for text, what in ((''.join(line for line in text_of().splitlines(True) if not line.startswith('mlb-')), 'mlb-serial-number is missing'),
                       ('serial-number = "unterminated', 'not a TOML file')):
        try:
            unit_identity.parse(text, 'identity.toml')
        except ValueError as error:
            refused(str(error), what, 'unterminated')
            continue
        check(False, f'refused: {what}')


def generator():
    print('== tooling/identity/gen-unit-identity.py')
    with tempfile.TemporaryDirectory(prefix='unit-identity-') as directory:
        home = Path(directory)
        first, second, installed = (home / f'.config/piano/{serial}/mac-identity.toml' for serial in (HW_SERIAL, 'a1b2c3d5', 'a1b2c3d6'))

        def write(path, umask, *options):
            return subprocess.run([sys.executable, str(IDENTITY / 'gen-unit-identity.py'), *options, str(path)],
                                  capture_output=True, text=True, umask=umask, env=clean_env())

        r = write(first, 0o400)   # a umask that would take the file's owner-read bit (the directory stays writable)
        check(r.returncode == 0 and r.stdout == f'wrote {first}\n' and r.stderr == '', 'a new file is written and the only output is "wrote OUT"')
        check(stat.S_IMODE(first.stat().st_mode) == 0o600, 'the file is mode 0600 whatever the umask')
        try:
            values = unit_identity.load(first)
        except ValueError:
            values = None
            check(False, 'the generated file loads under its own rules')
        if values is None:
            return
        listed = [line.split(' =', 1)[0] for line in first.read_text().splitlines() if line and not line.startswith('#')]
        check(listed == list(unit_identity.KEYS) and tuple(values) == unit_identity.KEYS, 'the file holds the five keys, in order, as strings')
        letters = set(string.ascii_uppercase + string.digits)
        serial, mlb, uuid, rom, chip = (values[key] for key in unit_identity.KEYS)
        check(len(serial) == 10 and set(serial) <= letters and not set(serial) & set('AEIOU'),
              'serial-number: 10 uppercase letters and digits with no vowel')
        check(len(unit_identity.SERIAL_ALPHABET) == 31 and set(unit_identity.SERIAL_ALPHABET) <= letters
              and set(string.digits) <= set(unit_identity.SERIAL_ALPHABET) and set('AEIOU').isdisjoint(unit_identity.SERIAL_ALPHABET),
              'the serial alphabet is the digits and the 21 uppercase consonants')
        check(len(mlb) == 17 and set(mlb) <= letters and mlb == mlb.upper(), 'mlb-serial-number: 17 uppercase letters and digits')
        check(len(unit_identity.MLB_ALPHABET) == 36 and set(unit_identity.MLB_ALPHABET) == letters, 'the MLB alphabet is the 26 letters and 10 digits')
        check(uuid == uuid.upper() and uuid[14] == '4' and uuid[19] in '89AB', 'platform-uuid: an uppercase version 4 UUID')
        check(rom == rom.lower() and int(rom[:2], 16) & 3 == 0, 'rom: 12 lowercase hex digits, unicast and not locally administered')
        check(len(chip) == 16 and int(chip, 16) not in (0, int(CHIP[1], 16)), 'unique-chip-id: 16 hex digits, not the build\'s shared one')
        check(not any(value in r.stdout + r.stderr for value in values.values()), 'the values are not printed')
        before = first.read_bytes()
        again = write(first, 0o022)
        check(again.returncode != 0 and first.read_bytes() == before and 'not overwritten' in again.stderr + again.stdout,
              'an existing file is refused and left as it was')
        check(not any(value in again.stdout + again.stderr for value in values.values()), 'the refusal does not print the values either')
        r = write(second, 0o000)
        check(r.returncode == 0 and stat.S_IMODE(second.stat().st_mode) == 0o600, 'a second file is mode 0600 under a 000 umask')
        other = unit_identity.load(second)
        check(all(values[key] != other[key] for key in unit_identity.KEYS), 'two files are two identities (all five values differ)')
        r = write(installed, 0o022, '--installed')
        check(r.returncode == 0 and 'unique-chip-id' not in installed.read_text()
              and tuple(unit_identity.load(installed)) == unit_identity.KEYS[:-1],
              '--installed: a unit with a macOS store keeps the chip identity its keychain items are wrapped under')


def make_adt(out, extra, env, tree=DEVICE):
    """make-piano-adt.py of TREE (the repository, or the staged reference) with the arguments every build here shares."""
    script = tree / 'tooling/adt/make-piano-adt.py'
    return subprocess.run([sys.executable, str(script), str(out), *CHIP, '--data', '--trust', '--no-bt-address', '--no-wifi-address',
                           *extra], capture_output=True, text=True, env=env, cwd=tree)


def child(children, name):
    return next(c for c in children if any(n == 'name' and v == name.encode() + b'\0' for n, v in c[0]))


def named(node, key):
    """The property KEY of a parsed node (None when absent)."""
    return dict(node[0]).get(key)


def reference(directory):
    """claude/next's make-piano-adt.py with its own modules in a tree of its own (dts, configs, board.toml and the fixtures
    symlinked), or None: where the ref does not resolve, or once it carries --unit-identity. Without the flag the ADT must be
    the bytes that script builds today."""
    try:
        shown = subprocess.run(['git', '-C', str(DEVICE), 'show', 'claude/next:tooling/adt/make-piano-adt.py'],
                               env=GIT_ENV, capture_output=True, check=True)
    except (subprocess.CalledProcessError, OSError):
        return None, 'claude/next does not resolve here'
    if b'--unit-identity' in shown.stdout:
        return None, 'none: claude/next carries --unit-identity already'
    tree = directory / 'reference'
    (tree / 'tooling/adt').mkdir(parents=True)
    for name in ('dts', 'configs', 'board.toml', 'tooling/adt/fixtures'):
        (tree / name).symlink_to(DEVICE / name)
    (tree / 'tooling/adt/make-piano-adt.py').write_bytes(shown.stdout)
    for name in ('ram_profiles.py', 'adt_memory_plan.py'):
        shown = subprocess.run(['git', '-C', str(DEVICE), 'show', f'claude/next:tooling/adt/{name}'], env=GIT_ENV, capture_output=True, check=True)
        (tree / 'tooling/adt' / name).write_bytes(shown.stdout)
    return tree, 'claude/next\'s, from before the feature'


def adt(directory, env):
    print('== make-piano-adt.py --unit-identity')
    fake = directory / 'mac-identity.toml'
    fake.write_text(text_of())
    before, why = reference(directory)
    print(f'  (the reference script: {why})')
    three = ('serial-number', 'mlb-serial-number', 'rom')
    for line, table in (('k27', 'configs/k27-adt.toml'), ('k273', 'configs/k273-adt.toml')):
        extra = ('--identity', table)
        plain, unit, old = (directory / f'{line}-{tag}.adt' for tag in ('plain', 'unit', 'before'))
        r = make_adt(plain, extra, env)
        check(r.returncode == 0, f'{line}: the ADT builds without the flag')
        if r.returncode != 0:
            continue
        root = parse_tree(plain.read_bytes())
        with open(DEVICE / table, 'rb') as stream:
            shared = tomllib.load(stream)['adt']['root']['string']['serial-number']
        check(named(root, 'mlb-serial-number') is None and named(child(root[1], 'chosen'), 'piano-unit-rom') is None
              and named(root, 'serial-number') == shared.encode() + b'\0',
              f'{line}: no flag, no mlb-serial-number and no piano-unit-rom; the serial is still the identity table\'s')
        r = make_adt(old, extra, env, before) if before is not None else None
        check(r is not None and r.returncode == 0 and old.read_bytes() == plain.read_bytes(),
              f'{line}: no flag, the ADT is byte for byte the one the script before the feature built ({len(plain.read_bytes())} bytes)')
        r = make_adt(unit, (*extra, '--unit-identity', str(fake)), env)
        check(r.returncode == 0 and 'with the unit Mac identity' in r.stdout
              and not any(value in r.stdout + r.stderr for value in FAKE.values()),
              f'{line}: --unit-identity builds, the note names it and prints no value')
        if r.returncode != 0:
            continue
        with_unit = parse_tree(unit.read_bytes())
        chosen, plain_chosen = child(with_unit[1], 'chosen'), child(root[1], 'chosen')
        got = (named(with_unit, 'serial-number'), named(with_unit, 'mlb-serial-number'), named(chosen, 'piano-unit-rom'))
        check(got == tuple(FAKE[key].encode() + b'\0' for key in three),
              f'{line}: root serial-number, root mlb-serial-number and /chosen piano-unit-rom are the file\'s')
        # Exactly those three: the rest of the tree is the no-flag ADT's.
        rest = [(n, named(root, 'serial-number') if n == 'serial-number' else v) for n, v in with_unit[0] if n != 'mlb-serial-number']
        check(rest == list(root[0]) and [(n, v) for n, v in chosen[0] if n != 'piano-unit-rom'] == list(plain_chosen[0])
              and [c for c in with_unit[1] if c is not chosen] == [c for c in root[1] if c is not plain_chosen],
              f'{line}: with the flag nothing else differs from the no-flag ADT')
        new = directory / 'new-unit.toml'
        new.write_text(text_of(**{'unique-chip-id': FAKE_CHIP}))
        r = make_adt(unit, (*extra, '--unit-identity', str(new)), env)
        check(r.returncode == 0 and FAKE_CHIP not in r.stdout + r.stderr
              and named(child(parse_tree(unit.read_bytes())[1], 'chosen'), 'unique-chip-id') == bytes.fromhex(FAKE_CHIP)[::-1],
              f'{line}: a new unit\'s unique-chip-id wins over the build\'s and is not printed')
    table = ('--identity', 'configs/k273-adt.toml')
    out = directory / 'serial.adt'

    def serial_is(result, serial):
        return result.returncode == 0 and named(parse_tree(out.read_bytes()), 'serial-number') == serial.encode() + b'\0'

    for serial in ('TESTSERIAL', 'TESTSERIAL0'):
        file = directory / 'serial.toml'
        file.write_text(text_of(**{'serial-number': serial}))
        check(serial_is(make_adt(out, (*table, '--unit-identity', str(file)), env), serial), f'the file\'s serial of {len(serial)} characters lands')
        check(serial_is(make_adt(out, (*table, '--serial-number', serial), env), serial), f'--serial-number of {len(serial)} characters lands')
    check(serial_is(make_adt(out, table, {**env, 'PIANO_MACOS_SERIAL': 'TESTSERIAL'}), 'TESTSERIAL'), 'PIANO_MACOS_SERIAL of 10 characters lands')
    check(make_adt(out, (*table, '--unit-identity', str(fake), '--serial-number', 'TESTSERIAL0'), env).returncode == 0,
          '--serial-number equal to the file\'s serial is accepted')
    r = make_adt(out, (*table, '--unit-identity', str(fake), '--serial-number', 'TESTSERIAL1'), env)
    refused(r.stderr + r.stdout, 'PIANO_MACOS_SERIAL) and --unit-identity give two serial-numbers', 'TESTSERIAL1')
    for bad in ('TESTSERIA', 'TESTSERIAL01', 'TESTSERIA-L'):
        r = make_adt(out, (*table, '--serial-number', bad), env)
        refused(r.stderr + r.stdout, '10 or 11 alphanumeric', bad)
    for key, value in ((key, values[0]) for key, values in BAD.items()):
        file = directory / 'broken.toml'
        file.write_text(text_of(**{key: value}))
        r = make_adt(out, (*table, '--unit-identity', str(file)), env)
        check(r.returncode != 0 and key in r.stderr + r.stdout
              and not any(shown in r.stderr + r.stdout for shown in (*FAKE.values(), value)),
              f'{key}: a malformed value is refused, no value echoed')
    r = make_adt(out, (*table, '--unit-identity', str(directory / 'none.toml')), env)
    check(r.returncode != 0 and 'unreadable' in r.stderr, 'a missing file is refused')


def plumbing():
    print('== tooling/k27/build-native-image.sh: the daily build')
    script = BUILD.read_text()
    check(subprocess.run(['/bin/bash', '-n', str(BUILD)]).returncode == 0, 'the script parses under /bin/bash 3.2')
    function = re.search(r'^unit_identity_file\(\) \{\n.*?^\}', script, re.S | re.M)
    command = re.search(r'^python3 tooling/adt/make-piano-adt\.py .*?> /dev/null', script, re.S | re.M)
    if function is None or command is None or 'UNIT_IDENTITY=$(unit_identity_file)' not in script:
        check(False, 'the script has unit_identity_file() and feeds the make-piano-adt.py call from it')
        return
    with tempfile.TemporaryDirectory(prefix='unit-identity-home-') as directory:
        home = Path(directory)
        file = home / '.config/piano' / HW_SERIAL / 'mac-identity.toml'
        file.parent.mkdir(parents=True)
        file.touch()
        # Canaries a lookup without the 8-hex gate would reach: one a "../" in the serial resolves to, one a 9-digit serial names.
        for name in ('.config/a1b2c3d5', '.config/piano/a1b2c3d45'):
            (home / name).mkdir(parents=True)
            (home / name / 'mac-identity.toml').touch()

        def look(hw=None, unit=None, with_home=True):
            """The function under PIANO_HW_SERIAL=HW and PIANO_SERIAL=UNIT (None: the variable absent)."""
            env = {'PATH': os.environ['PATH']}
            if with_home:
                env['HOME'] = str(home)
            if hw is not None:
                env['PIANO_HW_SERIAL'] = hw
            if unit is not None:
                env['PIANO_SERIAL'] = unit
            return subprocess.run(['/bin/bash', '-euo', 'pipefail', '-c', 'set -f\n' + function.group(0) + '\nunit_identity_file'],
                                  capture_output=True, text=True, env=env)

        def found(r, what):
            check(r.returncode == 0 and r.stdout == f'{file}\n', f'unit_identity_file: {what}')

        def nothing(r, what):
            check(r.returncode == 0 and r.stdout == '', f'unit_identity_file: nothing for {what}')

        for serial in (HW_SERIAL, HW_SERIAL.upper(), f' {HW_SERIAL}\n'):
            found(look(hw=serial), 'the unit\'s file is found (any case, whitespace trimmed)')
        found(look(unit=HW_SERIAL), 'the unit known as PIANO_SERIAL alone is found')
        found(look(hw='', unit=HW_SERIAL), 'an empty PIANO_HW_SERIAL falls back to PIANO_SERIAL')
        found(look(hw=HW_SERIAL, unit='a1b2c3d6'), 'PIANO_HW_SERIAL names the unit before PIANO_SERIAL')
        nothing(look(hw='a1b2c3d6', unit=HW_SERIAL), 'PIANO_HW_SERIAL naming a unit without a file, whatever PIANO_SERIAL says')
        for what, hw, unit, with_home in (('no serial variable', None, None, True), ('a serial that is not hex', 'a1b2c3g', None, True),
                                          ('a serial with a path in it', '../a1b2c3d5', None, True), ('a 9-digit serial', 'a1b2c3d45', None, True),
                                          ('a unit without a file', 'a1b2c3d6', None, True), ('no HOME', HW_SERIAL, None, False)):
            nothing(look(hw, unit, with_home), what)
        # The call itself, python3 and date stubbed: today's arguments, plus --unit-identity FILE only with a file.
        call = command.group(0).replace('\\\n', ' ').replace('> /dev/null', '')
        stubs = 'python3() { printf "%s\\n" "$@"; }\ndate() { printf "0\\n"; }\n'
        env = {'PATH': os.environ['PATH'], 'ADT_OUT': '/out/adt/piano-k27.adt', 'PIANO_SENSOR_PACK': '', 'PIANO_VMM_PRESENT': '',
               'PIANO_RAM_WINDOW': ''}
        expected = ['tooling/adt/make-piano-adt.py', '/out/adt/piano-k27.adt', '--unique-chip-id', '47554e5941480001',
                    '--data', '--trust', '--clock-floor', '0']
        for unit in ('', str(file)):
            r = subprocess.run(['/bin/bash', '-euo', 'pipefail', '-c', stubs + call], capture_output=True, text=True,
                               env={**env, 'UNIT_IDENTITY': unit})
            check(r.returncode == 0 and r.stdout.split('\n')[:-1] == [*expected, *(['--unit-identity', unit] if unit else [])],
                  f'the make-piano-adt.py arguments {"with" if unit else "without"} an identity file')


def main():
    formats()
    generator()
    if not research_ready():
        print('SKIP: no research tree (UNIXNU_RESEARCH) or dtc: the ADT build itself is not checked here')
    else:
        with tempfile.TemporaryDirectory(prefix='unit-identity-adt-') as directory:
            (Path(directory) / 'site').mkdir()
            # A fixed random-seed stream: two builds of one command are the same bytes, as in test-ram-profiles.py.
            (Path(directory) / 'site/sitecustomize.py').write_text(
                'import os, random\n_stream = random.Random(0x5049414e4f)\nos.urandom = lambda n: _stream.randbytes(n)\n')
            adt(Path(directory), clean_env(PYTHONPATH=str(Path(directory) / 'site')))
    plumbing()
    print(f'\n{"PASS" if not failures else "FAIL"}: {len(failures)} failure(s)')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
