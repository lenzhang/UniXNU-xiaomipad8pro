#!/usr/bin/env python3
"""Host test of the recorded-table unit profile kind (tooling/persist/unit_profile.py, layout_kind "recorded-table") and
maint-session's map rule that binds the persist dir's gpt.json to such a profile's recorded pins. No tablet, no device, no
per-unit data: every GPT pair here is SYNTHETIC, built in a temp dir by this test (a made-up 256 GB-class LUN 0 whose table
no rule computes: physical order userdata | linux_rootfs | shared_data | esp | macos_data, entry numbers out of disk order,
plus a filler entry the profile does not list).

 A. a recorded-table profile matching its bins loads (kind pad2, not legacy, installable, esp #5, the store, the pins);
    the serial binding holds (another serial is refused); a profile with no known marker is still refused
 B. tampered profiles are refused: moved esp, a non-EFI esp, other bins (another unit's table, with its own pins), a wrong
    pin, a moved store, another seed, a stray (non-driver) name, a renamed entry, a missing required name, overlapping
    extents, a wrong LUN 0 size, a missing bin
 C. tampered bins (re-pinned, so the pins do not catch them first): header CRC mismatch, entry-array CRC mismatch,
    primary/backup entry arrays that differ (each with valid CRCs), primary/backup headers that disagree, short bins
 D. maint-session (real code, in process): map_nodes + check_profile_layout(state 'new') pass on a disk holding the
    recorded table and refuse a disk holding another table
 E. maint-session --dry-run map (real CLI): gpt.json pinning the profile's recorded tables -> "ok"; a stale gpt.json (another
    table's pins) or none -> FAIL (a host-side check that stops a real run)

  python3 tooling/persist/test-unit-profile-recorded.py
"""
import copy
import hashlib
import importlib.util
import json
import os
import struct
import subprocess
import sys
import tempfile
import uuid
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import common  # noqa: E402
import unit_profile  # noqa: E402

lp = unit_profile._load_layout_module()
spec = importlib.util.spec_from_file_location('maint_session_under_test', HERE / 'maint-session.py')
ms = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ms)

B = common.LBA
SERIAL = 'recordedtest'
BLOCKS = 70000000                  # inside the 256 GB band, not a measured count: a made-up unit
GIB = 262144                       # 4 KiB blocks per GiB
SEED = 16
FILLER_TYPE = '2C86E742-745E-4FDD-BFD8-B6A7AC638772'
failures = []


def check(ok, what):
    print(('  ok    ' if ok else '  FAIL  ') + what, flush=True)
    if not ok:
        failures.append(what)


# ---------------------------------------------------------------------------------------------------------------------------
# synthetic GPT pairs

def table(blocks=BLOCKS, esp_first=None):
    """The made-up recorded table: [(number, name, first, last, type)] in disk order, plus the filler entry #1."""
    last_usable = blocks - 6
    userdata = (2048, 2048 + 16 * GIB - 1)
    rootfs = (userdata[1] + 1, userdata[1] + 8 * GIB)
    shared = (rootfs[1] + 1, rootfs[1] + 16 * GIB)
    esp_first = shared[1] + 1 if esp_first is None else esp_first
    esp = (esp_first, esp_first + GIB - 1)
    return [(1, 'misc', 6, 261, FILLER_TYPE),
            (2, 'userdata', *userdata, lp.USERDATA_TYPE),
            (3, 'linux_rootfs', *rootfs, lp.LINUX_TYPE),
            (6, 'shared_data', *shared, lp.SHARED_TYPE),
            (5, 'esp', *esp, lp.ESP_TYPE),
            (4, 'macos_data', esp[1] + 1, last_usable, lp.MACOS_DATA_TYPE)]


def entry_array(entries, count=128):
    arr = bytearray(count * 128)
    for number, name, first, last, type_guid in entries:
        e = (uuid.UUID(type_guid).bytes_le + uuid.uuid5(uuid.NAMESPACE_OID, f'{name}{number}').bytes_le +
             struct.pack('<QQQ', first, last, 0) + name.encode('utf-16-le').ljust(72, b'\0'))
        arr[(number - 1) * 128:number * 128] = e
    return bytes(arr)


def header(my, alt, entries_lba, arr, blocks, disk_guid, count=128):
    h = bytearray(92)
    struct.pack_into('<8sIII', h, 0, b'EFI PART', 0x00010000, 92, 0)
    struct.pack_into('<QQQQ', h, 24, my, alt, 6, blocks - 6)
    h[56:72] = uuid.UUID(disk_guid).bytes_le
    struct.pack_into('<QIII', h, 72, entries_lba, count, 128, zlib.crc32(arr))
    struct.pack_into('<I', h, 16, zlib.crc32(bytes(h)))
    return bytes(h).ljust(B, b'\0')


def gpt_pair(entries, blocks=BLOCKS, *, tail_entries=None, disk_guid='5EC0DE00-0000-4000-8000-000000000001'):
    """(head 6 LBAs, tail 5 LBAs) with valid CRCs; TAIL_ENTRIES makes the backup array another table."""
    arr = entry_array(entries)
    tarr = arr if tail_entries is None else entry_array(tail_entries)
    mbr = bytearray(B)
    mbr[446:462] = struct.pack('<BBBBBBBBII', 0, 0, 2, 0, 0xEE, 0xFF, 0xFF, 0xFF, 1, 0xFFFFFFFF)
    mbr[510:512] = b'\x55\xaa'
    head = bytes(mbr) + header(1, blocks - 1, 2, arr, blocks, disk_guid) + arr
    tail = tarr + header(blocks - 1, 1, blocks - 5, tarr, blocks, disk_guid)
    assert len(head) == 6 * B and len(tail) == 5 * B
    return head, tail


def write_pair(d, name, pair):
    head, tail = d / f'{name}-head.bin', d / f'{name}-tail.bin'
    head.write_bytes(pair[0])
    tail.write_bytes(pair[1])
    return head, tail


def sha(data):
    return hashlib.sha256(data).hexdigest()


def profile_for(entries, files, pair, blocks=BLOCKS, seed=SEED):
    """The recorded-table profile of a recorded pair (what a profile builder writes; only the driver's names are listed)."""
    mine = [{'index': n - 1, 'number': n, 'name': name, 'first': f, 'last': la, 'blocks': la - f + 1, 'type_guid': t}
            for n, name, f, la, t in entries if name in lp.DRIVER_NAMES]
    by = {e['name']: e for e in mine}
    window = lp.window_blocks(seed)
    md_last = by['macos_data']['last']
    dsl = md_last + 1 - lp.STORE_RESERVE - window
    return {'serial': SERIAL, 'layout_kind': unit_profile.RECORDED_MARKER,
            'recorded_gpt': {'head_file': str(files[0]), 'tail_file': str(files[1]),
                             'head_sha256': sha(pair[0]), 'tail_sha256': sha(pair[1][-5 * B:])},
            'layout': {'kind': unit_profile.RECORDED_MARKER, 'blocks': blocks, 'first_usable': 6, 'last_usable': blocks - 6,
                       'entries': mine, 'seed_gib': seed, 'window_blocks': window, 'store_blocks': by['macos_data']['blocks'],
                       'data_store_lba': dsl, 'store_bounds': [dsl, md_last], 'esp_first': by['esp']['first'],
                       'esp_blocks': by['esp']['blocks'],
                       'reserved_tail': {'first': blocks - 5, 'last': blocks - 6, 'blocks': 0}}}


def save(d, name, profile):
    path = d / f'{name}.json'
    path.write_text(json.dumps(profile, indent=1))
    return path


def refused(d, name, profile, what, expect=None, serial=SERIAL):
    try:
        unit_profile.resolve(save(d, name, profile), serial)
        check(False, f'{what}: refused (it LOADED)')
    except ValueError as exc:
        text = str(exc)
        check(expect is None or expect in text, f'{what}: refused ({text[:150]})')


# ---------------------------------------------------------------------------------------------------------------------------
# A. a matching profile loads; the serial binding; no marker

def part_a(d, entries, files, pair):
    print('== A. a recorded-table profile matching its bins loads')
    base = profile_for(entries, files, pair)
    path = save(d, 'good', base)
    layout, src = unit_profile.resolve(path, SERIAL)
    t = base['layout']
    check(layout.kind == 'pad2' and not layout.legacy and layout.installable == (True, []),
          f'loads as an installable unit profile ({layout!r}, from {src})')
    check(layout.esp_number == 5 and layout.esp_first == t['esp_first'] and layout.esp_blocks == GIB and
          layout.lun0_blocks == BLOCKS and layout.tail_lba == BLOCKS - 5,
          f'esp #5 at LBA {layout.esp_first}+{layout.esp_blocks}, LUN 0 {layout.lun0_blocks} blocks')
    check(layout.data_store_lba == t['data_store_lba'] and layout.store_last == BLOCKS - 6,
          f'the bound store at {layout.data_store_lba}..{layout.store_last}')
    check(layout.gpt_current_pins == (sha(pair[0]), sha(pair[1])), 'gpt_current_pins = the recorded bins\' sha256')
    check(layout.gpt_old_pins is None and layout.root_parts == ('linux_rootfs',),
          'no stock_gpt pins; linux_rootfs is the root partition')
    check(set(layout.part_keys) == {'userdata', 'linux_rootfs', 'shared_data', 'esp', 'macos_data'} and
          layout.nodes['esp'] == 'sda5' and layout.nodes['macos_data'] == 'sda4' and layout.nodes['shared_data'] == 'sda6',
          'part keys = the profile\'s names; nodes follow the entry numbers (out of disk order)')
    check(unit_profile.pad1_layout().gpt_current_pins is None, 'the fixed pad1 layout carries no recorded pins')
    refused(d, 'good-other-serial', base, 'the profile for another serial', 'not unit', serial='someoneelse')
    p = copy.deepcopy(base)
    del p['layout_kind']
    refused(d, 'nomarker', p, 'a profile with no layout_kind marker', 'marker')
    return base


# ---------------------------------------------------------------------------------------------------------------------------
# B. tampered profiles

def entry(p, name):
    return next(e for e in p['layout']['entries'] if e['name'] == name)


def part_b(d, base, other_files, other_pair):
    print('== B. tampered profiles are refused')

    def tamper(name, f, what, expect=None):
        p = copy.deepcopy(base)
        f(p)
        refused(d, name, p, what, expect)

    def moved_esp(p):                                 # self-consistent (shared_data shrunk to make room): only the bins refuse it
        sh, e = entry(p, 'shared_data'), entry(p, 'esp')
        sh['last'] -= 2048
        sh['blocks'] -= 2048
        e['first'] -= 2048
        e['last'] -= 2048
        p['layout']['esp_first'] = e['first']
    tamper('moved-esp', moved_esp, 'esp moved 8 MiB down (entry + esp_first)', 'recorded GPT bins\' entries')
    tamper('esp-first-only', lambda p: p['layout'].update(esp_first=p['layout']['esp_first'] + 2048),
           'esp_first not the esp entry', 'esp_first/esp_blocks')
    tamper('esp-type', lambda p: entry(p, 'esp').update(type_guid=lp.LINUX_TYPE), 'an esp entry of another type',
           'esp_first/esp_blocks')
    tamper('other-bins', lambda p: p['recorded_gpt'].update(
        head_file=str(other_files[0]), tail_file=str(other_files[1]),
        head_sha256=sha(other_pair[0]), tail_sha256=sha(other_pair[1])),
        'another unit\'s bins (with their own pins) as the record', 'recorded GPT bins\' entries')
    tamper('other-bin-files', lambda p: p['recorded_gpt'].update(head_file=str(other_files[0]), tail_file=str(other_files[1])),
           'other bins under this profile\'s pins', 'not the pinned tables')
    tamper('wrong-head-pin', lambda p: p['recorded_gpt'].update(head_sha256='0' * 64), 'a wrong head pin',
           'not the pinned tables')
    tamper('wrong-tail-pin', lambda p: p['recorded_gpt'].update(tail_sha256='f' * 64), 'a wrong tail pin',
           'not the pinned tables')
    tamper('bad-pin', lambda p: p['recorded_gpt'].update(head_sha256='xyz'), 'a pin that is no sha256', 'sha256 hex digest')
    tamper('moved-store', lambda p: p['layout'].update(data_store_lba=p['layout']['data_store_lba'] + 1,
                                                       store_bounds=[p['layout']['data_store_lba'] + 1, BLOCKS - 6]),
           'the store moved one block', 'store rule')
    tamper('other-seed', lambda p: p['layout'].update(seed_gib=32), 'another seed size (32 GiB)', 'store rule')
    tamper('seed-out-of-range', lambda p: p['layout'].update(seed_gib=8), 'a seed below the minimum')
    tamper('stray-name', lambda p: entry(p, 'shared_data').update(name='macos_root_a'), 'a stray (non-driver) name',
           'all of them the driver')
    tamper('renamed', lambda p: entry(p, 'linux_rootfs').update(name='linux_data'),
           'a driver name the recorded entry does not carry', 'recorded GPT bins\' entries')
    tamper('no-userdata', lambda p: p['layout'].update(entries=[e for e in p['layout']['entries'] if e['name'] != 'userdata']),
           'no userdata entry', 'need userdata, esp, macos_data')
    tamper('dup-name', lambda p: entry(p, 'shared_data').update(name='esp'), 'a duplicate name', 'duplicate')
    tamper('number-index', lambda p: entry(p, 'shared_data').update(index=2), 'number != index + 1', 'whole extent')
    tamper('blocks-wrong', lambda p: entry(p, 'shared_data').update(blocks=1), 'an entry whose blocks != last - first + 1',
           'whole extent')

    def overlap(p):
        e = entry(p, 'linux_rootfs')
        e['last'] += 2048
        e['blocks'] += 2048
    tamper('overlap', overlap, 'overlapping extents', 'overlapping')
    tamper('lun-size', lambda p: p['layout'].update(blocks=BLOCKS + 2048, last_usable=BLOCKS + 2048 - 6),
           'a wrong LUN 0 size', 'not the recorded GPT')
    tamper('lun-class', lambda p: p['layout'].update(blocks=1 << 20, last_usable=(1 << 20) - 6),
           'a LUN 0 of no known class', 'no LUN 0 of a known class')
    tamper('last-usable', lambda p: p['layout'].update(last_usable=BLOCKS - 40), 'last_usable != blocks - 6',
           'no LUN 0 of a known class')
    tamper('missing-bin', lambda p: p['recorded_gpt'].update(head_file=str(d / 'nonexistent-head.bin')), 'a missing bin',
           'unusable')
    tamper('no-recorded', lambda p: p.pop('recorded_gpt'), 'no recorded_gpt', 'sha256 hex digest')
    tamper('no-layout', lambda p: p.pop('layout'), 'no layout table', 'no layout table')


# ---------------------------------------------------------------------------------------------------------------------------
# C. tampered bins, re-pinned (the CRC / identity checks refuse them, not the pins)

def part_c(d, entries):
    print('== C. tampered recorded bins (re-pinned) are refused')
    head, tail = gpt_pair(entries)

    def repinned(name, pair, what, expect):
        files = write_pair(d, name, pair)
        refused(d, name, profile_for(entries, files, pair), what, expect)

    h = bytearray(head)
    h[B + 56] ^= 1                                    # the disk GUID: header CRC no longer matches
    repinned('hdr-crc', (bytes(h), tail), 'a primary header CRC mismatch', 'fails its CRC')
    t = bytearray(tail)
    t[4 * B + 57] ^= 1
    repinned('alt-hdr-crc', (head, bytes(t)), 'a backup header CRC mismatch', 'fails its CRC')
    h = bytearray(head)
    h[2 * B + 56] ^= 1                                # the filler's name: the array CRC no longer matches
    repinned('arr-crc', (bytes(h), tail), 'a primary entry-array CRC mismatch', 'fails its CRC')
    t = bytearray(tail)
    t[57] ^= 1
    repinned('alt-arr-crc', (head, bytes(t)), 'a backup entry-array CRC mismatch', 'fails its CRC')
    other = [(n, 'misc2' if name == 'misc' else name, f, la, ty) for n, name, f, la, ty in entries]
    repinned('arrays-differ', gpt_pair(entries, tail_entries=other),
             'primary and backup entry arrays differ (each with valid CRCs)', 'entry arrays differ')
    head2, _ = gpt_pair(entries)
    arr = entry_array(entries)
    bad_alt = arr + header(BLOCKS - 1, 1, BLOCKS - 5, arr, BLOCKS + 8, '5EC0DE00-0000-4000-8000-000000000001')   # the backup states another usable range
    repinned('headers-disagree', (head2, bad_alt), 'primary and backup headers that disagree', 'headers disagree')
    repinned('short', (head[:5 * B], tail), 'a head bin of 5 LBAs', 'not 6 + 5 LBAs')
    repinned('not-efi', (head[:B] + b'XFI PART' + head[B + 8:], tail), 'a header without the EFI PART signature',
             'fails its CRC')


# ---------------------------------------------------------------------------------------------------------------------------
# D. maint-session's layout checks (real map_nodes + check_profile_layout) on a disk holding a recorded pair

class Tablet:
    """The bits of maint-session.Session that map_nodes / check_profile_layout use; tablet.sh map answers MAPPING."""

    def __init__(self, layout, mapping):
        self.layout, self.mapping, self.execute, self.state, self.lines = layout, mapping, True, {}, []

    def t(self, *argv, timeout=120):
        assert argv == ('map',), argv
        return dict(self.mapping)

    def save(self, **kw):
        self.state.update(kw)

    def need(self, ok, what):
        self.lines.append(('ok    ' if ok else 'STOP  ') + what)
        if not ok:
            raise ms.Stop(what)

    def log(self, text):
        self.lines.append(text)


def tablet_map(entries, names, blocks=BLOCKS):
    """What tablet.sh map reports for NAMES (node, start and size in 512-byte units) on a disk holding ENTRIES."""
    by = {name: (n, f, la) for n, name, f, la, _ in entries}
    r = {'lun0': 'sda', 'lun0_block_size': str(B), 'lun0_bytes': str(blocks * B), 'mounted': '0',
         'boot_a': 'sdd8 0 196608', 'boot_b': 'sdd40 0 196608', 'vendor_boot_a': 'sdd12 0 196608',
         'init_boot_a': 'sdd14 0 16384'}
    for name in names:
        n, f, la = by.get(name, (None, None, None))
        r[name] = f'sda{n} {f * 8} {(la - f + 1) * 8}' if n else 'none'
    return r


def layout_checks(layout, entries):
    s = Tablet(layout, tablet_map(entries, layout.part_keys))
    try:
        ms.map_nodes(s)
        ms.check_profile_layout(s, state='new')
        return True, s.lines[-1]
    except ms.Stop as exc:
        return False, str(exc)


def part_d(base_path, entries, other_entries):
    print('== D. maint-session map_nodes + check_profile_layout on the recorded table')
    layout, _ = unit_profile.resolve(base_path, SERIAL)
    ok, last = layout_checks(layout, entries)
    check(ok, f'the recorded table passes the profile\'s extent checks ({last})')
    ok, last = layout_checks(layout, other_entries)
    check(not ok, f'another table (esp elsewhere) is refused: {last}')
    swapped = [(5 if n == 4 else 4 if n == 5 else n, name, f, la, ty) for n, name, f, la, ty in entries]
    ok, last = layout_checks(layout, swapped)
    check(not ok, f'the same extents under other partition numbers are refused: {last}')


# ---------------------------------------------------------------------------------------------------------------------------
# E. maint-session --dry-run map: gpt.json must pin the profile's recorded tables

def dry_map(d, name, profile_path, gpt_json):
    out = d / f'persist-{name}'
    out.mkdir()
    (d / 'home').mkdir(exist_ok=True)
    if gpt_json is not None:
        (out / 'gpt.json').write_text(json.dumps(gpt_json))
    env = {'PATH': os.environ.get('PATH', '/usr/bin:/bin'), 'HOME': str(d / 'home'), 'PIANO_PERSIST_OUT': str(out)}
    r = subprocess.run([sys.executable, str(HERE / 'maint-session.py'), '--serial', SERIAL, '--profile', str(profile_path),
                        '--dry-run', 'map'], capture_output=True, text=True, env=env, cwd=str(d), timeout=600)
    return r.returncode, r.stdout + r.stderr


def part_e(d, base_path, pair, other_pair):
    print('== E. maint-session --dry-run map: gpt.json bound to the recorded pins')
    pins = {'gpt-head.bin': {'sha256': sha(pair[0])}, 'gpt-tail.bin': {'sha256': sha(pair[1])}}
    rc, log = dry_map(d, 'match', base_path, pins)
    line = next((x for x in log.splitlines() if 'gpt.json (' in x), '')
    check(rc == 0 and line.startswith('  ok    ') and 'host-side check(s) would stop' not in log,
          f'gpt.json pinning the recorded tables: rc {rc}, "{line.strip().replace(str(d), "$T")}"')
    if rc != 0:
        print(log[-2000:])
    stale = {'gpt-head.bin': {'sha256': sha(other_pair[0])}, 'gpt-tail.bin': {'sha256': sha(other_pair[1])}}
    for name, gpt_json, what in (('stale', stale, 'a stale gpt.json (another table\'s pins)'),
                                 ('half', {**pins, 'gpt-tail.bin': stale['gpt-tail.bin']}, 'a gpt.json with another tail pin'),
                                 ('none', None, 'no gpt.json')):
        rc, log = dry_map(d, name, base_path, gpt_json)
        line = next((x for x in log.splitlines() if 'gpt.json (' in x), '')
        check(line.startswith('  FAIL  ') and 'gpt.json (' in log.split('host-side check(s) would stop a real run:', 1)[-1],
              f'{what}: refused, counted as a check that stops a real run ("{line.strip().replace(str(d), "$T")}")')


def main():
    with tempfile.TemporaryDirectory(prefix='unit-profile-recorded.') as td:
        d = Path(td)
        entries = table()
        pair = gpt_pair(entries)
        files = write_pair(d, 'unit', pair)
        other_entries = table(esp_first=table()[4][2] - 16 * GIB)     # another unit: the esp 16 GiB lower, inside shared
        other_entries = [x for x in other_entries if x[1] != 'shared_data']
        other_pair = gpt_pair(other_entries, disk_guid='5EC0DE00-0000-4000-8000-000000000002')
        other_files = write_pair(d, 'other', other_pair)
        base = part_a(d, entries, files, pair)
        base_path = save(d, 'base', base)
        part_b(d, base, other_files, other_pair)
        part_c(d, entries)
        part_d(base_path, entries, other_entries)
        part_e(d, base_path, pair, other_pair)
    print(f'\n{"ALL PASS" if not failures else f"{len(failures)} FAIL"}')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
