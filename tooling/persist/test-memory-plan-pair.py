#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host test of maint-session.py's memory-plan pair rule (no tablet, no fastboot, no NAS; test-persist.py's fake tablet).

The RAM-window pair rule only looks at an ADT's darwinboot-memory-size. The universal ADT's 5114 MiB placeholder window is
below every DarwinBoot's 8 GiB bound, so until 2026-12-10 the installer took any DarwinBoot for an ADT with the memory-plan
placeholders, and such a pair boots the old plan (the placeholders stay zero). The rule now (the step-3 build's host gate G12,
made the installer's own): an ESP whose ADT carries memory-plan placeholders needs a boot_a whose DarwinBoot writes them. The
FD's DarwinBoot is read from the boot image, the ADT from the ESP image, and a refusal names both SHA-256 values.

  1. the rule itself, in process: an ESP ADT's placeholders against a boot_a FD;
  2. sessions on the fake tablet: the step-2 pair and the step-3 pair pass; a mismatch is refused before any write (esp-final,
     boot-a, rollback boot-a) and by the host-side preflight before any step runs; the rollbacks in the right order pass.
"""
import argparse
import contextlib
import hashlib
import importlib.util
import io
import json
import lzma
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import uuid
from pathlib import Path
from unittest.mock import Mock, patch

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import common  # noqa: E402

spec = importlib.util.spec_from_file_location('tp', HERE / 'test-persist.py')
tp = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tp)
failures = tp.failures
spec = importlib.util.spec_from_file_location('maint', HERE / 'maint-session.py')
maint = importlib.util.module_from_spec(spec)
spec.loader.exec_module(maint)
memory = common.by_path('adt_memory_plan', common.DEVICE / 'tooling/adt/adt_memory_plan.py')

LZMA_GUID = uuid.UUID('ee4e5898-3914-4259-9d6e-dc7bd79403cf').bytes_le   # the guided section check-fd-patch.py reads
FIVE = [name for name, _ in memory.PLACEHOLDERS[:5]]   # the universal memory-plan set (darwinboot/0006)
SIXTH, WHY = memory.PLACEHOLDERS[5][0], memory.OPTIONAL_PLACEHOLDERS[0][0]
HELD = memory.OPTIONAL_PLACEHOLDERS[1][0]   # darwinboot-memory-held: the held list 0006 publishes (STATUS-20261210 E4)
DMA = 'piano-fastrpc-dma'
ALL = sorted(FIVE + [SIXTH, WHY])   # the order the refusals and the ok lines list them in
WINDOW = 5362417664       # 5114 MiB: the universal ADT's old-FD fallback request (the w49-step3 ESP records' ram_window)
# boot_a stand-ins by what their DarwinBoot writes: the FDs of the step-3 round (w49-step3 RECORD.md 3.2 and gate G12)
FDS = {'old': FIVE,                 # fd-KC 4fe4ce23, step-2's v6: the plan, no inherited-DMA count
       'g16': FIVE + [SIXTH],       # fd-G16 b199b75b: the count, no diagnostic record
       'new': FIVE + [SIXTH, WHY],  # fd-Guc 320b313a, step-3's v7: both
       'held': FIVE + [SIXTH, WHY, HELD],   # a DarwinBoot with the held list: both, and the list
       'dma': FIVE + [SIXTH, WHY, HELD, DMA],
       'noplan': []}                # 8bdbd13d, pad1's v11: before firmware/patches/darwinboot/0006
RECORDS = {'old': 'boot-v6.json', 'g16': 'boot-v7g.json', 'new': 'boot-v7.json', 'held': 'boot-v8h.json',
           'dma': 'boot-v12.json', 'noplan': 'boot-v11.json'}


def fake_fd(names):
    """An FD stand-in: a firmware volume whose LZMA guided section (FVMAIN_COMPACT's) holds the ASCII property names its
    DarwinBoot writes, where a built one holds DarwinBoot.efi's literals. Not visible in the stored bytes: only in the section."""
    volume = b'FVMAIN fixture\0' + b''.join(name.encode() + b'\0' for name in names) + bytes(64)
    packed = lzma.compress(volume, format=lzma.FORMAT_ALONE)
    return (bytes(0x1000) + struct.pack('<I', 24 + len(packed))[:3] + b'\x02' + LZMA_GUID + struct.pack('<HH', 24, 1)
            + packed)


def boot_fixture(out, kind):
    """A partition-sized signed-image stand-in (test-persist.py's shape) whose kernel field carries the FD stand-in, and its
    boot-vN.json record with the 13 GiB DarwinBoot window bound every FD since darwinboot/0001 has."""
    image = out / f'boot-{kind}-signed.img'
    with image.open('wb') as stream:
        stream.write(b'ANDROID!' + bytes(4096 - 8) + fake_fd(FDS[kind]))
        stream.truncate(common.BOOT_PARTITION_BYTES)
    common.write_json(out / RECORDS[kind], {
        'series': 7, 'fd': {'sha256': hashlib.sha256(fake_fd(FDS[kind])).hexdigest(), 'ram_window': common.DARWIN_WINDOW_MAX},
        'signed': {image.name: {'sha256': common.sha(image)}}})
    return image.name


def adt(*props):
    """test-persist.py's minimal ADT (a legacy L2 line asking for WINDOW), with these /chosen memory-plan properties."""
    def node(properties, children=()):
        return (struct.pack('<II', len(properties), len(children)) +
                b''.join(struct.pack('<32sI', key, len(value)) + value + bytes(-len(value) % 4) for key, value in properties)
                + b''.join(children))
    chosen = [(b'name', b'chosen\0'), (b'darwinboot-memory-size', struct.pack('<Q', WINDOW))]
    chosen += [(name.encode(), bytes(size)) for name, size in props]
    return node([(b'name', b'device-tree\0')], [node(chosen)])


def make_esp(image, adt_bytes):
    """test-persist.py's make_test_esp with the ADT given: one XNU entry, the KC fixture, this ADT."""
    menu = ('[boot]\ndefault = "macos-diag"\n[[entry]]\nid = "macos-diag"\ntype = "xnu"\n'
            'path = "Payloads/kernel.macho"\nargs = "piano-reset-after=240"\n')
    with tempfile.TemporaryDirectory() as temp:
        efi = Path(temp) / 'EFI'
        payload = efi / 'UniXNU/Payloads'
        payload.mkdir(parents=True)
        (payload.parent / 'unixnu.toml').write_text(menu)
        (payload / 'kernel.macho').write_bytes(tp.kc_bytes(tp.prelink_plist()))
        (payload / 'kernel.macho.adt').write_bytes(adt_bytes)
        for path in (efi, *efi.rglob('*')):
            os.utime(path, (1262304000, 1262304000))
        env = dict(os.environ, MTOOLS_SKIP_CHECK='1', TZ='UTC', SOURCE_DATE_EPOCH='1262304000')
        subprocess.run(['mformat', '-C', '-F', '-S', '5', '-M', '4096', '-T', str(common.ESP_BLOCKS), '-h', '1', '-s', '1',
                        '-c', '1', '-H', str(common.ESP_FIRST), '-v', 'PIANOESP', '-N', '50494e4f', '-i', str(image), '::'],
                       env=env, check=True)
        subprocess.run(['mcopy', '-i', str(image), '-s', '-Q', '-m', str(efi), '::/'], env=env, check=True)


def fixtures(out):
    """Into a fake tablet's out/persistent (esp-test.img there is the legacy ADT): the four boot_a stand-ins and the step-2 and
    the step-3 ESPs. -> ({ESP record name: record}, {boot kind: contents SHA-256})."""
    boots = {kind: common.sha(out / boot_fixture(out, kind)) for kind in FDS}
    step3 = memory.add_optional_placeholders(memory.add_memory_plan_placeholders(adt()), [WHY])
    rec = json.loads((out / 'esp-test.json').read_text())
    esps = {}
    held = memory.add_optional_placeholders(step3, [HELD])
    dma = memory.add_optional_placeholders(held, [DMA])
    for name, adt_bytes in (('esp-step2', adt(*memory.PLACEHOLDERS[:5])), ('esp-step3', step3),
                            ('esp-held', held), ('esp-dma', dma)):
        make_esp(out / f'{name}.img', adt_bytes)
        common.write_json(out / f'{name}.json', {**rec, 'image': f'{name}.img', 'sha256': common.sha(out / f'{name}.img'),
                                                 'ram_window': WINDOW})
        esps[name] = json.loads((out / f'{name}.json').read_text())
    return esps, boots


def stop(fn, *args):
    """What a step run as a real one stopped with, '' when it did not (its lines are not printed)."""
    try:
        with contextlib.redirect_stdout(io.StringIO()):
            fn(*args)
    except maint.Stop as exc:
        return str(exc)
    return ''


def rule(tmp, fixtures_dir, pins):
    """In process (a dry-run session collects what would stop a real one): ESP ADT x boot_a FD, and the readers themselves."""
    print('== the memory-plan pair rule: an ESP ADT\'s placeholders against the boot_a FD (in process)')
    check = tp.check
    root, out, _, _ = tp.build_fake(tmp, fixtures_dir, backup=fixtures_dir)
    esps, boots = fixtures(out)
    legacy = json.loads((out / 'esp-test.json').read_text())
    unknown = common.sha(out / 'boot-test-signed.img')     # test-persist.py's stand-in: no FD inside
    check(SIXTH == 'piano-inherited-dma' and WHY == 'piano-inherited-dma-why' and HELD == 'darwinboot-memory-held'
        and memory.has_memory_plan(memory.add_optional_placeholders(memory.add_memory_plan_placeholders(adt()), [WHY]))
        and set(memory.memory_plan_properties(adt(*memory.PLACEHOLDERS[:5]))) == set(FIVE),
        'the fixtures: the step-3 ADT is the six-name set plus the optional record, the step-2 ADT the five names')
    check(not any(name.encode() + b'\0' in fake_fd(FDS['new']) for name in maint.plan_names()),
          'the names are not visible in the stored FD bytes (compressed): the reader opens the LZMA section')
    for kind, names in FDS.items():
        check(maint.fd_plan_names(fake_fd(names)) == set(names), f'fd_plan_names: the {kind} FD writes {names}')
    check(maint.fd_plan_names(b'ANDROID!' + os.urandom(4096)) is None, 'fd_plan_names: bytes without the section are no FD')
    args = argparse.Namespace(dry_run=True, layout=None, session=tmp / 'rule-session', serial=None, new_backup=False,
                              esp='esp-step2.img')
    with patch.dict(os.environ, {'PIANO_TEST_NO_REAL_DEVICE': '1'}), patch.object(maint, 'OUT', out), \
            patch.multiple(common, **pins):
        s = maint.Session(args)
        check({name: s.esp_markers(rec) for name, rec in esps.items()} == {'esp-step2': set(FIVE), 'esp-step3': set(ALL),
              'esp-held': set(ALL + [HELD]), 'esp-dma': set(ALL + [HELD, DMA])}
              and s.esp_markers(legacy) == set() and s.esp_markers(None) == set(),
              'esp_markers: base properties, held list and FastRPC DMA are read from the ESP ADT')
        check(set(maint.plan_names()) >= {WHY, HELD, DMA},
              'plan_names: the optional diagnostics, held list and FastRPC DMA require a matching FD when present')
        check({kind: s.fd_writes(sha) for kind, sha in boots.items()} == {kind: set(names) for kind, names in FDS.items()},
              'fd_writes: each boot_a image names what its FD writes')
        check(s.fd_writes(unknown) is None and s.fd_writes('ab' * 32) is None,
              'fd_writes: a stand-in without an FD and unknown contents are unknown (None)')
        (out / 'rollback').mkdir()
        shutil.copyfile(out / 'boot-old-signed.img', out / 'rollback' / 'boot_a-kept-signed.img')
        (out / 'boot-old-signed.img').unlink()
        s.fds.pop(boots['old'])
        check(s.fd_writes(boots['old']) == set(FIVE),
              'fd_writes: a former boot_a kept in a directory below out/persistent, with no record naming it (a rollback image)')
        rows = [  # what, boot kind (None: the stand-in; a SHA-256: one that boots no ESP), ESP, refused, the names the FD lacks
            ('the step-3 pair: the step-3 boot_a with the step-3 ESP', 'new', 'esp-step3', False, []),
            ('the step-2 pair: the step-2 boot_a with the step-2 ESP', 'old', 'esp-step2', False, []),
            ('the step-3 boot_a with the step-2 ESP', 'new', 'esp-step2', False, []),
            ('the fd-G16 boot_a with the step-2 ESP', 'g16', 'esp-step2', False, []),
            ('the step-2 boot_a with the step-3 ESP', 'old', 'esp-step3', True, [SIXTH, WHY]),
            ('the fd-G16 boot_a with the step-3 ESP (the optional record)', 'g16', 'esp-step3', True, [WHY]),
            ('an FD before 0006 with the step-2 ESP', 'noplan', 'esp-step2', True, FIVE),
            ('an FD before 0006 with the step-3 ESP', 'noplan', 'esp-step3', True, ALL),
            ('a stand-in without an FD with the step-3 ESP', None, 'esp-step3', True, ALL),
            ('the step-3 boot_a with a legacy ESP', 'new', 'esp-test', False, []),
            ('an FD before 0006 with a legacy ESP', 'noplan', 'esp-test', False, []),
            ('a stand-in without an FD with a legacy ESP', None, 'esp-test', False, []),
            ('an ESP with the held list and the DarwinBoot that writes it', 'held', 'esp-held', False, []),
            ('FastRPC DMA and held list with the DarwinBoot that writes both', 'dma', 'esp-dma', False, []),
            ('the held-list DarwinBoot with a FastRPC DMA ESP', 'held', 'esp-dma', True, [DMA]),
            ('the FastRPC DMA DarwinBoot with an earlier held-list ESP', 'dma', 'esp-held', False, []),
            ('the step-3 boot_a with the ESP that asks for the held list', 'new', 'esp-held', True, [HELD]),
            ('the fd-G16 boot_a with the ESP that asks for the held list', 'g16', 'esp-held', True, sorted([WHY, HELD])),
            ('the step-2 boot_a with the ESP that asks for the held list', 'old', 'esp-held', True, sorted([SIXTH, WHY, HELD])),
            ('an FD before 0006 with the ESP that asks for the held list', 'noplan', 'esp-held', True, sorted(ALL + [HELD])),
            ('a stand-in without an FD with the ESP that asks for the held list', None, 'esp-held', True, sorted(ALL + [HELD])),
            ('Ubuntu\'s boot_a with the step-3 ESP (it boots no ESP)', common.BOOT_A_SHA256, 'esp-step3', False, []),
            ('stock Android\'s boot_a with the step-3 ESP (it boots no ESP)', common.ANDROID_BOOT_A_SHA256, 'esp-step3', False, []),
        ]
        for what, kind, esp, refused, gone in rows:
            sha = unknown if kind is None else kind if isinstance(kind, str) and kind not in FDS else boots[kind]
            record = legacy if esp == 'esp-test' else esps[esp]
            s.dry_failures.clear()
            with contextlib.redirect_stdout(io.StringIO()):   # the session's own lines; the checks below print their own
                s.pair(sha, record, what)
            text = '\n'.join(s.dry_failures)
            check(bool(s.dry_failures) == refused, f'{what}: {"refused" if refused else "passes"}')
            if refused:
                check(record['sha256'] in text and sha in text and what in text and 'boots the old plan' in text
                      and f'carries memory-plan placeholders {gone}' in text,
                      f'{what}: the refusal names the ESP\'s and the boot_a\'s SHA-256 and the placeholders the FD lacks')
                if kind is None:
                    check('no image of boot_a' in text and 'not proven' in text, f'{what}: an unknown FD is refused as unproven')
        s.dry_failures.clear()
        with contextlib.redirect_stdout(io.StringIO()):
            s.pair(None, esps['esp-step3'], 'a dry run with a fresh state')
        check(len(s.dry_failures) == 1 and 'boot_a unknown contents (sha256 -)' in s.dry_failures[0]
              and 'not proven' in s.dry_failures[0],
              'a session that has not read boot_a yet (a dry run with a fresh state) is told the pair is not proven')
        # The two callers whose window check never reached a pair rule: rollback esp (esp_back) and the RAM boot (ram-boot-a).
        backed = Mock(execute=True, a=argparse.Namespace(rollback_esp=None),
                      state={'esp_rollback': {'image': 'esp-step3.img', 'sha256': esps['esp-step3']['sha256']}},
                      preflight_esp=Mock(return_value=esps['esp-step3']), tablet_boot_a=Mock(return_value=boots['old']))
        backed.esp_window, backed.esp_markers, backed.pair_plan, backed.need, backed.log = (
            s.esp_window, s.esp_markers, s.pair_plan, s.need, s.log)
        s.execute = True
        with patch.object(maint, 'esp_write_target', return_value=('sda', 'sda37')), \
                patch.object(maint, 'check_phase_a_layout', return_value=False):
            text = stop(maint.esp_back, backed)
        check(f'the memory plan of the backed-up ESP esp-step3.img with boot_a on the tablet: ESP esp-step3.img (sha256 '
              f'{esps["esp-step3"]["sha256"]}) carries memory-plan placeholders {[SIXTH, WHY]}, which boot_a boot-old-signed.img '
              f'(sha256 {boots["old"]}) does not write' in text,
              'rollback esp refuses to restore the step-3 ESP while the step-2 FD is on the tablet (esp_back)')
        s.a, s.wait = argparse.Namespace(boot_image='boot-g16-signed.img', esp='esp-step3.img'), Mock(return_value=False)
        text = stop(maint.ram_boot_a, s)
        check(f'the memory plan of the ESP on the tablet with this FD: ESP esp-step3.img (sha256 {esps["esp-step3"]["sha256"]}) '
              f'carries memory-plan placeholders {[WHY]}, which boot_a boot-g16-signed.img (sha256 {boots["g16"]}) does not write'
              in text, 'ram-boot-a refuses to boot the fd-G16 image over the step-3 ESP')
        s.a = argparse.Namespace(boot_image='boot-new-signed.img', esp='esp-step3.img')
        check(stop(maint.ram_boot_a, s).startswith('no ABL fastboot'), 'ram-boot-a with the step-3 image goes on to the device step')


def sessions(tmp, fixtures_dir, pins):
    print('== maint-session.py on a fake tablet: the step-2 and the step-3 pairs; a mismatch refused before any write')
    root, out, window, old = tp.build_fake(tmp, fixtures_dir, backup=fixtures_dir)
    _, boots = fixtures(out)
    env, base = tp.fake_session(tmp, root, out, pins)
    base += ['--http-port', '18045', '--nc-port', '19045']

    def run(*steps, expect=0):
        r = subprocess.run(base + list(steps), capture_output=True, text=True, env=env, timeout=3600)
        log = r.stdout + r.stderr
        (tmp / 'session-out.txt').open('a').write(log)
        if r.returncode != expect:
            print(log[-3000:])
        tp.check(r.returncode == expect, f'maint-session.py {" ".join(steps)} -> {r.returncode} (want {expect})')
        return log

    step2, step3 = ['--esp', 'esp-step2.img', '--esp-final', 'esp-step2.img'], ['--esp', 'esp-step3.img', '--esp-final', 'esp-step3.img']
    old_boot, new_boot = ['--boot-image', 'boot-old-signed.img'], ['--boot-image', 'boot-new-signed.img']
    esp_sha = {name: common.sha(out / f'{name}.img') for name in ('esp-test', 'esp-step2', 'esp-step3')}
    lun0, lun4 = root / 'lun0.img', root / 'lun4.img'
    esp_region = lambda: tp.sha_region(lun0, common.ESP_FIRST * tp.B, common.ESP_BLOCKS * tp.B)   # noqa: E731
    boot_a = lambda: tp.sha_region(lun4, tp.LUN4['boot_a'][1], tp.LUN4['boot_a'][2])              # noqa: E731

    # The existing step-2 pair still passes: its ADT has the five universal placeholders, the step-2 FD writes them.
    log = run('map', 'backup', 'gpt', 'store', 'esp', 'boot-a', 'check', *old_boot, *step2)
    tp.check(f"are written by boot_a boot-old-signed.img (sha256 {boots['old']})'s DarwinBoot" in log and
             f'ESP esp-step2.img (sha256 {esp_sha["esp-step2"]})' in log,
             'the step-2 pair: the step-2 ESP\'s five placeholders with the step-2 boot_a pass, both named')
    tp.check(esp_region() == esp_sha['esp-step2'] and boot_a() == boots['old'], '... and both are written')
    installed = tp.snapshot(root, window, old)
    # ESP first (the wrong order): the step-3 ESP with the step-2 boot_a on the tablet.
    log = run('--dry-run', 'map', 'backup', 'esp-final', 'check', *step3, '--new-backup')
    tp.check('would stop a real run' in log and esp_sha['esp-step3'] in log and boots['old'] in log,
             'dry run, esp-final before boot-a: the step-3 ESP with the step-2 boot_a is reported as a stop, both SHA-256 values')
    log = run('map', 'backup', 'esp-final', 'check', *step3, '--new-backup', expect=3)
    tp.check('STOPPED: the memory plan of esp-step3.img with boot_a on the tablet: ESP esp-step3.img (sha256 '
             f'{esp_sha["esp-step3"]}) carries memory-plan placeholders {[SIXTH, WHY]}, which boot_a boot-old-signed.img '
             f'(sha256 {boots["old"]}) does not write -> that pair boots the old plan' in log,
             'esp-final refuses the step-3 ESP while the step-2 FD is on the tablet: the refusal names both SHA-256 values')
    tp.check('  WRITE ' not in log and esp_region() == esp_sha['esp-step2'] and boot_a() == boots['old'] and
             tp.snapshot(root, window, old) == installed, '... before any write: nothing was written, every region as it was')
    # The host-side preflight, before any step runs: a session that writes both, with an FD that lacks the record.
    log = run('map', 'boot-a', 'esp-final', 'check', '--boot-image', 'boot-g16-signed.img', *step3, expect=3)
    tp.check('-- step' not in log and 'STOPPED: esp-final esp-step3.img with --boot-image boot-g16-signed.img in this session: '
             f'ESP esp-step3.img (sha256 {esp_sha["esp-step3"]}) carries memory-plan placeholders {[WHY]}, which boot_a '
             f'boot-g16-signed.img (sha256 {boots["g16"]}) does not write' in log,
             'the preflight refuses a session writing the step-3 ESP with the fd-G16 boot_a before any step runs')
    log = run('--dry-run', 'map', 'boot-a', 'esp-final', 'check', '--boot-image', 'boot-g16-signed.img', *step3)
    tp.check('would stop a real run' in log and
             f'esp-final esp-step3.img with --boot-image boot-g16-signed.img in this session: ESP esp-step3.img (sha256 '
             f'{esp_sha["esp-step3"]}) carries memory-plan placeholders {[WHY]}, which boot_a boot-g16-signed.img (sha256 '
             f'{boots["g16"]}) does not write' in log,
             '... its dry run lists the same stop (a dry run goes on through the steps and reports it at the end)')
    # boot_a first (the right order): the matching step-3 pair.
    log = run('map', 'boot-a', 'esp-final', 'check', *new_boot, *step3)
    tp.check(f"the memory-plan placeholders {ALL} of ESP esp-step3.img (sha256 {esp_sha['esp-step3']}) are written by boot_a "
             f"boot-new-signed.img (sha256 {boots['new']})'s DarwinBoot" in log,
             'the step-3 pair: boot-a then esp-final pass, both SHA-256 values named')
    tp.check(boot_a() == boots['new'] and esp_region() == esp_sha['esp-step3'], '... and both are written')
    step3_state = tp.snapshot(root, window, old)
    # The reverse pair: an older DarwinBoot under the step-3 ESP, by rollback or by a new boot-a.
    log = run('rollback', 'boot-a', *new_boot, *step3, expect=3)
    tp.check(f"the boot_a backup (boot-old-signed.img) with the ESP on the tablet: ESP esp-step3.img (sha256 {esp_sha['esp-step3']}) "
             f'carries memory-plan placeholders {[SIXTH, WHY]}, which boot_a boot-old-signed.img (sha256 {boots["old"]}) does not write'
             in log and boot_a() == boots['new'], 'rollback boot-a refuses the step-2 FD while the step-3 ESP is on the tablet')
    log = run('map', 'boot-a', '--boot-image', 'boot-g16-signed.img', *step3, expect=3)
    tp.check(f'carries memory-plan placeholders {[WHY]}' in log and boot_a() == boots['new'],
             'boot-a refuses to write the fd-G16 image under the step-3 ESP; boot_a untouched')
    log = run('map', 'boot-a', '--boot-image', 'boot-test-signed.img', *step3, expect=3)
    tp.check('no image of boot_a boot-test-signed.img' in log and 'not proven' in log and boot_a() == boots['new'],
             'boot-a refuses an image whose FD cannot be read under the step-3 ESP; boot_a untouched')
    # The rollbacks in the right order: the ESP first (the step-2 ESP with the step-3 boot_a passes), then boot_a.
    run('rollback', 'esp-final', 'boot-a', *new_boot, *step3)
    after = tp.snapshot(root, window, old)
    tp.check(esp_region() == esp_sha['esp-step2'] and boot_a() == boots['old'] and
             all(after[key] == step3_state[key] for key in ('gpt-head', 'gpt-tail', 'boot_b', 'manifest', 'store-region')) and
             all(after[key] == installed[key] for key in ('gpt-head', 'gpt-tail', 'boot_b', 'manifest', 'store-region')),
             'rollback esp-final, then rollback boot-a: the step-2 pair again, everything else as it was')


def main():
    os.environ['PIANO_TEST_NO_REAL_DEVICE'] = '1'   # nothing here may run a real fastboot
    tmp = Path(tempfile.mkdtemp(prefix='piano-memory-plan-pair-'))
    try:
        fixtures_dir = tmp / 'fixtures'
        pins = tp.make_install_fixtures(fixtures_dir)
        (tmp / 'rule').mkdir()
        rule(tmp / 'rule', fixtures_dir, pins)
        (tmp / 'sessions').mkdir()
        sessions(tmp / 'sessions', fixtures_dir, pins)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print(f'\n{"PASS" if not failures else "FAIL"}: {len(failures)} failure(s)')
    sys.exit(1 if failures else 0)


if __name__ == '__main__':
    main()
