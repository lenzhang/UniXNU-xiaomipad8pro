#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the offline graph validator against packets from gpr_host."""
from copy import deepcopy
import importlib.util
import json
import os
from pathlib import Path
import shlex
import struct
import subprocess
import sys
import tempfile

spec = importlib.util.spec_from_file_location('gpr_validate', Path(__file__).with_name('gpr-validate.py'))
GPR = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = GPR
spec.loader.exec_module(GPR)


def load_fixture():
    if len(sys.argv) > 1:
        return json.loads(Path(sys.argv[1]).read_text())
    audio = Path(__file__).resolve().parents[2] / 'package/PianoAudio'
    sources = [
        audio / 'tests/gpr_host.c',
        audio / 'AudioMicNs.c',
        audio / 'AudioSpkProt.c',
        audio / 'AudioSequence.c',
        audio / 'PianoAudioReach.c',
        audio / 'PianoGpr.c',
    ]
    with tempfile.TemporaryDirectory(prefix='gpr-validator-') as tmp:
        binary = Path(tmp) / 'gpr_host'
        cc = shlex.split(os.environ.get('CC', 'cc'))
        subprocess.run([*cc, '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror',
                        '-I', str(audio), *map(str, sources), '-lm', '-o', str(binary)], check=True)
        out = subprocess.check_output([str(binary), '--fixture'], text=True)
        return json.loads(out)


fixture = load_fixture()
checks = 0
transactions = fixture['transactions']


def check(document, expected=None, catalog=None):
    global checks
    try:
        GPR.validate(document, catalog or GPR.Catalog())
    except GPR.Invalid as exc:
        assert expected and expected in str(exc), str(exc)
    else:
        assert expected is None, f'validator accepted a case expected to fail on {expected}'
    checks += 1


def find(op, occurrence=0):
    return [i for i, item in enumerate(transactions) if item['ack']['opcode'] == op][occurrence]


def change(index, field, value, expected):
    altered = deepcopy(fixture)
    item = altered['transactions'][index]
    data = bytearray.fromhex(item['packet_hex'])
    struct.pack_into('<I', data, field, value)
    item['packet_hex'] = data.hex()
    check(altered, expected)


def raw_packet(op, dest, token, payload):
    size = len(payload) + 24
    return struct.pack('<6I', size << 8 | 0x60, 0x302, 0x100, dest, token, op) + payload


def command(op, dest, token, payload, **ack):
    return {'packet_hex': raw_packet(op, dest, token, payload).hex(),
            'ack': {'opcode': op, 'token': token, 'status': 0, **ack}}


def with_apm(payload):
    return struct.pack('<4I', 0, 0, 0, len(payload)) + payload


def with_param(iid, pid, payload):
    return struct.pack('<4I', iid, pid, len(payload), 0) + payload


check(fixture)
write, mapped, opened, configured, started = (find(op) for op in (GPR.WRITE, GPR.MAP, GPR.OPEN, GPR.SET, GPR.START))
# Header, address range, map handle, parameter layout and target.
change(write, 0, 0x1860, 'invalid GPR header')
change(write, 4, 0x0301, 'APPS to ADSP')
change(write, 12, 0x6002, 'wrong shared-memory endpoint')
change(write, 32, 6, 'outside its acknowledged map')
change(write, 36, 1 << 24, 'outside its acknowledged map')
change(write, 24, 0xffffffe0, 'overflowing DMA span')
change(mapped, 40, 0x801000, 'outside the supplied DMA window')
change(mapped, 32, 0x90000001, 'overflowing DMA span')
change(opened, 36, 0xffffffff, 'in-band APM length')
change(configured, 40, 0x6001, 'unopened IID')
change(configured, 48, 0xffffffff, 'extends beyond')
change(find(GPR.SET, 1), 60, (15 << 16) + 32, 'extends beyond')  # MFC channel array
change(find(GPR.SET, 2), 68, 0x10, 'TDM slot mask')  # outside the declared four slots

# Mutate a normal writer link after decoding the actual GRAPH_OPEN body.
# Connections must reference real IIDs and use nonzero port IDs.
open_writer = find(GPR.OPEN, 1)
def bad_connection(word, value, expected):
    data = bytes.fromhex(transactions[open_writer]['packet_hex'])
    start = 40
    for _, pid, body in GPR.parameters(memoryview(data)[40:]):
        if pid == GPR.DATA_LINK:
            change(open_writer, start + 16 + word * 4, value, expected)
            return
        start += GPR.align(16 + len(body), 8)
    raise AssertionError('fixture contains no data link')

bad_connection(0, 0xffffffff, 'record count exceeds')
bad_connection(2, 0, 'reserved port zero')
bad_connection(3, 0x6009, 'unknown IID')

oob = find(GPR.OPEN, 4)
change(oob, 24, 0x90070008, 'overflowing DMA span')
change(oob, 36, 0x20000, 'outside its acknowledged map')
altered = deepcopy(fixture)
del altered['transactions'][oob]['oob_hex']
check(altered, 'out-of-band payload length')
altered = deepcopy(fixture)
altered['transactions'][started]['ack']['token'] += 1
check(altered, 'acknowledgment token')
altered = deepcopy(fixture)
altered['transactions'][0]['ack']['state'] = 0
check(altered, 'positive SPF readiness response')
# A rejected START advances neither graph nor endpoint state.
altered = deepcopy(fixture)
altered['transactions'][find(GPR.START, 1)]['ack']['status'] = 1
check(altered, 'graph that is not started')
altered = deepcopy(fixture)
altered['transactions'].insert(write + 1, altered['transactions'].pop(find(GPR.UNMAP)))
check(altered, 'UNMAP names an unknown or running DMA map')

# Unknown, bounded extension properties and metadata are kept compatible.
extra = command(GPR.SET, GPR.APM, 200, with_apm(with_param(0x6050, 0x0800aa00, b'\x00' * 5)))
altered = deepcopy(fixture)
altered['transactions'].insert(configured + 1, extra)
pkt = GPR.packet(bytes.fromhex(transactions[write]['packet_hex']), 512)
words = list(struct.unpack('<11I', pkt.payload))
words[-1] = 4
altered['transactions'][write + 1] = command(GPR.WRITE, pkt.dest, pkt.token, struct.pack('<11I', *words) + b'\x00' * 4)
check(altered)

# Compressed format updates use variable-sized nested headers.
aac = struct.pack('<3I4HI', 6, GPR.AAC_FORMAT, 12, 0, 2, 2, 0, 48000)
compressed = deepcopy(fixture)
compressed['transactions'].insert(write, command(GPR.MEDIA_FORMAT, pkt.dest, 201, aac))
check(compressed)
bad_aac = struct.pack('<3I4HI', 6, GPR.AAC_FORMAT, 12, 0, 2, 2, 32, 48000)
compressed['transactions'][write] = command(GPR.MEDIA_FORMAT, pkt.dest, 201, bad_aac)
check(compressed, 'extends beyond')

# Compare the wire bytes against synthetic ACDB evidence, including a real
# calibration size mismatch. The owner can pass the private export to the
# same validator when running this fixture against the rooted capture.
library_mid = 0x0700101F
library_name = 'example_audio_decoder.so.1'
sg, iid, mid, pid = 0x4005, 0x6050, 0x0700101A, 0x0800aa00
export = {'schema': 1, 'databases': [{'name': 'synthetic', 'definitions': {'speaker':
          {'modules': [{'subgraph': sg, 'iid': iid, 'mid': mid}]}},
          'calibration': {str(sg): [{'parameters': [{'iid': iid, 'pid': pid, 'size': 5}]}]}}],
          'libraries': {'decoder': {'mid': library_mid, 'library': library_name, 'file_present': True,
                                    'captured_entrypoints': ['probe', 'init']}}}
check(altered, catalog=GPR.Catalog(export, 'synthetic'))
export['databases'][0]['calibration'][str(sg)][0]['parameters'][0]['size'] = 12
check(altered, 'size disagrees with the ACDB', GPR.Catalog(export, 'synthetic'))
export['databases'][0]['definitions']['speaker']['modules'][0]['mid'] += 1
check(fixture, 'different MID in the ACDB', GPR.Catalog(export, 'synthetic'))

# AMDB loader path with returned handle, matching local registration and
# an unload after the module is no longer used by any graph.
catalog = GPR.Catalog(export, 'synthetic')
load_body = struct.pack('<6I', GPR.ADSP, 0, 1, library_mid, 0, 0)
unload_body = struct.pack('<6I', GPR.ADSP, 0, 1, library_mid, 7, 0)
load = command(GPR.LOAD, GPR.AMDB, 2, with_apm(load_body), module_handles={str(library_mid): 7})
unload = command(GPR.UNLOAD, GPR.AMDB, 3, with_apm(unload_body))
loading = {'dma_windows': [], 'registered_modules': {str(library_mid): library_name},
           'transactions': [transactions[0], load, unload]}
check(loading, catalog=catalog)
altered = deepcopy(loading)
altered['registered_modules'][str(library_mid)] = 'unverified.so'
check(altered, 'missing captured library evidence', catalog)
altered = deepcopy(loading)
altered['transactions'][1]['ack']['module_handles'] = {}
check(altered, 'lacks module handles', catalog)
altered = deepcopy(loading)
altered['transactions'][2] = command(GPR.UNLOAD, GPR.AMDB, 3, with_apm(load_body))
check(altered, 'UNLOAD handle does not match', catalog)

print(f'PASS graph-aware GPR regressions: {checks} checks')
