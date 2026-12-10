#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Export AudioReach topology and calibration indices from a local ACDB capture.

The files contain module and graph metadata only. Offsets are absolute in the
named ACDB member. Calibration bytes stay in the source capture.
"""
import argparse
from collections import Counter
import importlib.util
import json
from pathlib import Path
import struct
import sys
import tarfile
import tempfile
import xml.etree.ElementTree as ET

spec = importlib.util.spec_from_file_location('acdb_reader', Path(__file__).with_name('spk-prot-extract.py'))
SPE = importlib.util.module_from_spec(spec)
spec.loader.exec_module(SPE)

SPEAKER = 'PAL_DEVICE_OUT_SPEAKER'
SPEAKER_MIC = 'PAL_DEVICE_IN_SPEAKER_MIC'
VI = 'PAL_DEVICE_IN_VI_FEEDBACK'
EXTERNAL_EC = 'PAL_DEVICE_IN_EXT_EC_REF'
DEEP = 'PAL_STREAM_DEEP_BUFFER'
VOICE = 'PAL_STREAM_VOICE_UI'
COMPRESSED = 'PAL_STREAM_COMPRESSED'

KEY_NAMES = {
    0xA1000000: 'STREAM_RX', 0xA2000000: 'DEVICE_RX', 0xA3000000: 'DEVICE_TX',
    0xAB000000: 'INSTANCE', 0xAC000000: 'DEVICE_PP_RX', 0xAD000000: 'DEVICE_PP_TX',
    0xB1000000: 'STREAM_TX', 0xBC000000: 'STREAM_CONFIG',
}
# AudioReach API/Linux MIDs and the matching entries in the ADSP AMDB registry.
MODULE_NAMES = {
    0x07001000: 'WR_SH', 0x07001003: 'PCM_CNV', 0x07001009: 'PLACEHOLDER_DECODER',
    0x0700100E: 'TDM_SINK', 0x0700100F: 'TDM_SOURCE', 0x07001015: 'MFC',
    0x0700101F: 'AAC_DEC', 0x0700102D: 'FFECNS', 0x0700102F: 'FLAC_DEC',
    0x07001031: 'SMECNS-v2', 0x07001036: 'WMA_STD_DEC', 0x07001037: 'WMA_PRO_DEC',
    0x10001110: 'SP_TX', 0x10001111: 'SP_RX',
}
LIBRARIES = {
    'AAC_DEC': (0x0700101F, 'aac_dec_module.so.1', 'capi_aac_dec'),
    'FLAC_DEC': (0x0700102F, 'flac_dec_module.so.1', 'capi_flac_dec'),
    'WMA_STD_DEC': (0x07001036, 'wmastd_dec_module.so.1', 'capi_wmastd_dec'),
    'WMA_PRO_DEC': (0x07001037, 'wmapro_dec_module.so.1', 'capi_wmapro_dec'),
    'FFECNS': (0x0700102D, 'ffecns_module_VUI_viii.so.1', 'capi_ffecns'),
    'SMECNS-v2': (0x07001031, 'smecns_v2_module_fvxiii.so.1', 'capi_smecns_v2'),
}
MEMBERS = ('odm/etc/acdbdata/Mi/Mi_acdb_cal.acdb', 'vendor/etc/acdbdata/sun_mtp/MTP_acdb_cal.acdb')
TOPOLOGY_IDS = {0x08001000, 0x08001001, 0x08001002, 0x08001003, 0x08001004, 0x08001061}


def csv_words(value):
    return tuple(part.strip() for part in value.split(',') if part.strip())


def key_rules(root, path, attribute, names):
    rows = []
    for element in root.findall(path):
        matches = sorted(set(csv_words(element.get(attribute, ''))) & names)
        for name in matches:
            for rule in element.findall('keys_and_values'):
                vector = {int(k.get('key'), 0): int(k.get('value'), 0) for k in rule.findall('graph_kv')}
                if vector:
                    rows.append({'name': name, 'selectors': dict(rule.attrib), 'keys': vector})
    return rows


def read_pal(resource_root, kv_root):
    devices = {}
    for element in resource_root.iter():
        name = element.findtext('id')
        if element.tag not in ('in-device', 'out-device') or name not in {SPEAKER_MIC, SPEAKER, VI, EXTERNAL_EC}:
            continue
        fields = ('back_end_name', 'max_channels', 'channels', 'samplerate', 'bit_width',
                  'snd_device_name', 'ec_enable', 'ext_ec_ref_enabled', 'speaker_protection_enabled')
        info = {key: element.findtext(key) for key in fields if element.find(key) is not None}
        info['ec_rx_devices'] = [device.text for device in element.findall('ec_rx_device/id')]
        info['usecases'] = {}
        for usecase in element.findall('usecase'):
            stream = usecase.findtext('name')
            if stream in (DEEP, VOICE, COMPRESSED):
                overrides = [{**cfg.attrib, **{key: cfg.findtext(key) for key in fields if cfg.find(key) is not None}}
                             for cfg in usecase.findall('custom-config')]
                info['usecases'][stream] = {
                    **{key: usecase.findtext(key) for key in fields if usecase.find(key) is not None},
                    'effective_ec_enable': usecase.findtext('ec_enable', info.get('ec_enable')),
                    'custom_configs': overrides,
                }
        devices[name] = info
    rules = key_rules(kv_root, './/stream', 'type', {DEEP, VOICE, COMPRESSED})
    rules += key_rules(kv_root, './/device', 'id', {SPEAKER, SPEAKER_MIC, VI, EXTERNAL_EC})
    rules += key_rules(kv_root, './/devicepp', 'id', {SPEAKER, SPEAKER_MIC})
    return {'devices': devices, 'key_rules': rules}


def matches(vector, required):
    return all(vector.get(k) == v for k, v in required.items())


def graph_classes(vector, subgraphs, pal):
    labels = set()
    for rule in pal['key_rules']:
        if not matches(vector, rule['keys']):
            continue
        name = rule['name']
        if name == COMPRESSED and rule['selectors'].get('Direction') == 'RX':
            labels.add('compressed-playback')
        if name in (DEEP, VOICE) and (rule['selectors'].get('Direction') == 'TX' or name == VOICE):
            if vector.get(0xA3000000) == 0xA3000001:
                labels.add(f'SPEAKER_MIC/{name.removeprefix("PAL_STREAM_")}')
            elif name == VOICE and vector.get(0xAD000000) == 0xAD000001:
                labels.add('FFECNS/VOICE_UI')
        if name == SPEAKER_MIC:
            streams = csv_words(rule['selectors'].get('StreamType', ''))
            labels.update(f'SPEAKER_MIC/{stream.removeprefix("PAL_STREAM_")}/device-pp'
                          for stream in streams if stream in (DEEP, VOICE))
    if vector.get(0xAD000000) == 0xAD000001:
        labels.add('FFECNS key vector')
    if SPE.SG_VI in subgraphs and matches(vector, SPE.VI_GKV):
        labels.add('VI protection candidate')
    if SPE.SG_DEV in subgraphs and matches(vector, SPE.SPK_GKV):
        labels.add('speaker protection candidate')
    # The V/I vector can be a bare endpoint; follow all the speaker-mic EC
    # device-PP variants, including telephony paths that use the same EC MID.
    if vector.get(0xA3000000) == 0xA3000001 and 0xAD000000 in vector:
        labels.add('SPEAKER_MIC/device-pp')
    return labels


def pool_object(acdb, offset):
    start = acdb.at('POOL', offset)
    size = acdb.u32(start, end=acdb.end('POOL'))
    end = start + 4 + size if size else acdb.end('POOL')
    if end > acdb.end('POOL'):
        raise SPE.AcdbError(f'POOL object at {start:#x} exceeds chunk')
    return start + 4, end


def graph_links(acdb, offset):
    p, end = pool_object(acdb, offset)
    count = acdb.u32(p, end=end)
    p += 4
    links = {}
    for _ in range(count):
        sg, n = acdb.u32(p, 2, end=end)
        links[sg] = acdb.words(p + 8, n, end=end)
        p += 8 + n * 4
    return links


def topology(acdb, data_offset, sg):
    result = {'id': sg, 'modules': [], 'data_links': [], 'control_links': [],
              'properties': [], 'spf': []}
    recognized = 0
    for pid, start, end in acdb.spf_blocks(data_offset, sg):
        result['spf'].append({'pid': pid, 'offset': start, 'size': end - start})
        if pid not in TOPOLOGY_IDS:
            continue
        recognized += 1
        count = acdb.u32(start, end=end)
        p = start + 4
        for _ in range(count):
            if pid == 0x08001002:
                subgraph, container, n = acdb.u32(p, 3, end=end)
                pairs = acdb.words(p + 12, n * 2, end=end)
                for mid, iid in zip(pairs[::2], pairs[1::2]):
                    result['modules'].append({'mid': mid, 'iid': iid, 'subgraph': subgraph,
                                              'container': container, 'name': MODULE_NAMES.get(mid)})
                p += 12 + n * 8
            elif pid == 0x08001004:
                a, ap, b, bp = acdb.u32(p, 4, end=end)
                result['data_links'].append({'source': a, 'source_port': ap, 'destination': b, 'destination_port': bp})
                p += 16
            else:
                if pid == 0x08001061:
                    a, ap, b, bp, n = acdb.u32(p, 5, end=end)
                    item = {'source': a, 'source_port': ap, 'destination': b, 'destination_port': bp, 'properties': []}
                    result['control_links'].append(item)
                    p += 20
                else:
                    identifier, n = acdb.u32(p, 2, end=end)
                    item = {'kind': pid, 'id': identifier, 'properties': []}
                    result['properties'].append(item)
                    p += 8
                for _ in range(n):
                    prop, size = acdb.u32(p, 2, end=end)
                    p += 8
                    if size > end - p:
                        raise SPE.AcdbError(f'property at {p:#x} exceeds SPF block')
                    field = {'pid': prop, 'offset': p, 'size': size}
                    if prop == 0x08001015 and pid == 0x08001003 and size >= 8:
                        field['max_inputs'], field['max_outputs'] = acdb.u32(p, 2, end=p + size)
                    if prop == 0x08001062 and pid == 0x08001061:
                        intents = acdb.u32(p, end=p + size)
                        field['intents'] = acdb.words(p + 4, intents, end=p + size)
                    item['properties'].append(field)
                    p += size
    return result, recognized


def calibration(acdb, wanted):
    tables = {}
    persistent = acdb.persistent()
    cslu_end = acdb.end('CSLU')
    p = acdb.at('CSLU')
    count = acdb.u32(p, end=cslu_end)
    p += 4
    for _ in range(count):
        sg, n = acdb.u32(p, 2, end=cslu_end)
        p += 8
        entries = acdb.words(p, n * 2, end=cslu_end)
        p += n * 8
        if sg not in wanted:
            continue
        for cakt, cdlu in zip(entries[::2], entries[1::2]):
            key_offset, lut = acdb.at('CAKT', cakt), acdb.at('CDLU', cdlu)
            nk, rows = acdb.u32(lut, 2, end=acdb.end('CDLU'))
            if acdb.u32(key_offset, end=acdb.end('CAKT')) != nk:
                raise SPE.AcdbError(f'inconsistent calibration key count at {lut:#x}')
            keys = acdb.words(key_offset + 4, nk, end=acdb.end('CAKT'))
            row_words = nk + 3
            if rows > (acdb.end('CDLU') - lut - 8) // (row_words * 4):
                raise SPE.AcdbError(f'truncated calibration lookup at {lut:#x}')
            for row in range(rows):
                *values, dd, offsets, data_list = acdb.words(lut + 8 + row * row_words * 4, row_words, end=acdb.end('CDLU'))
                de, do = acdb.at('CDDE', dd), acdb.at('CDDO', offsets)
                de_end, do_end = acdb.end('CDDE'), acdb.end('CDDO')
                pairs = acdb.words(de + 4, acdb.u32(de, end=de_end) * 2, end=de_end)
                locations = acdb.words(do + 4, acdb.u32(do, end=do_end), end=do_end)
                parameters = []
                for (iid, pid), offset in zip(zip(pairs[::2], pairs[1::2]), locations):
                    if offset == 0xffffffff:
                        continue
                    at = acdb.at('POOL', offset)
                    size = acdb.u32(at, end=acdb.end('POOL'))
                    if size > acdb.end('POOL') - at - 4:
                        raise SPE.AcdbError(f'calibration blob at {at:#x} exceeds POOL')
                    parameters.append({'iid': iid, 'pid': pid, 'offset': at + 4, 'size': size, 'persistent': pid in persistent})
                tables.setdefault(sg, []).append({'keys': dict(zip(keys, values)), 'pool_index': data_list,
                                                  'parameters': parameters})
    return tables


def coverage(done, total):
    return {'parsed': done, 'total': total, 'percent': round(100 * done / total, 2) if total else None}


def export_database(name, data, pal):
    acdb = SPE.Acdb(data)
    vectors = list(acdb.graph_rows())
    graphs, definitions, cache = [], {}, {}
    unknown = Counter()
    parsed_spf = spf_total = references = 0
    for vector, list_offset, data_offset in vectors:
        links = graph_links(acdb, list_offset)
        labels = graph_classes(vector, links, pal)
        if not labels:
            continue
        refs = []
        for sg in links:
            location = data_offset, sg
            if location not in cache:
                row, recognized = topology(acdb, data_offset, sg)
                # Many vectors share the same subgraph records in POOL.
                key = f'{sg:#010x}@{row["spf"][0]["offset"]:#x}' if row['spf'] else f'{sg:#010x}@pool+{data_offset:#x}'
                if key not in definitions:
                    definitions[key] = row
                    parsed_spf += recognized
                    spf_total += len(row['spf'])
                    unknown.update(hex(block['pid']) for block in row['spf'] if block['pid'] not in TOPOLOGY_IDS)
                cache[location] = key
            refs.append(cache[location])
        references += len(links)
        mids = {m['mid'] for ref in refs for m in definitions[ref]['modules']}
        labels.update(name for mid, name in MODULE_NAMES.items() if mid in mids and name in ('SMECNS-v2', 'FFECNS', 'SP_RX', 'SP_TX'))
        graphs.append({'keys': vector, 'classes': sorted(labels), 'subgraph_links': links, 'definitions': refs,
                       'pool_list_offset': list_offset, 'pool_data_offset': data_offset})
    return {'name': name, 'acdb_size': len(data), 'graphs': graphs, 'definitions': definitions,
            'calibration': calibration(acdb, {row['id'] for row in definitions.values()}),
            'coverage': {'key_vectors': coverage(len(vectors), len(vectors)), 'selected_vectors': len(graphs),
                         'subgraph_references': coverage(sum(len(g['definitions']) for g in graphs), references),
                         'spf_structures': coverage(parsed_spf, spf_total), 'opaque_spf_ids': dict(unknown)}}


def matches_at(data, needle):
    start = 0
    while (offset := data.find(needle, start)) >= 0:
        yield offset
        start = offset + 1


def firmware_registry(directory):
    """Find AMDB's dynamic CAPI records by their library and tag pointers."""
    metadata = (directory / 'adsp.mdt').read_bytes()
    if len(metadata) < 52 or metadata[:6] != b'\x7fELF\x01\x01':
        raise SPE.AcdbError('ADSP MDT must have a little-endian ELF32 header')
    table = struct.unpack_from('<I', metadata, 28)[0]
    width, count = struct.unpack_from('<HH', metadata, 42)
    if width < 32 or table + width * count > len(metadata):
        raise SPE.AcdbError('truncated ADSP MDT program headers')
    segments = []
    for i in range(count):
        kind, _, va, _, size = struct.unpack_from('<5I', metadata, table + i * width)
        if kind == 1 and size:
            member = directory / f'adsp.b{i:02d}'
            if member.is_file():
                data = member.read_bytes()
                if len(data) >= size:
                    segments.append((member.name, va, data[:size]))
    registry = {}
    for name, (expected, library, tag) in LIBRARIES.items():
        filenames, tags = ({va + offset for _, va, data in segments
                           for offset in matches_at(data, value.encode() + b'\x00')
                           if offset == 0 or data[offset - 1] == 0} for value in (library, tag))
        records = []
        for member, va, data in segments:
            for filename in filenames:
                for at in matches_at(data, struct.pack('<I', filename)):
                    if at < 12 or at + 8 > len(data) or (va + at) % 4:
                        continue
                    kind, mid, revision, _, tag_ptr = struct.unpack_from('<5I', data, at - 12)
                    if tag_ptr in tags and kind and mid and revision:
                        records.append({'mid': mid, 'revision': revision, 'type': kind, 'file': member, 'offset': at - 12})
        if any(record['mid'] != expected for record in records):
            raise SPE.AcdbError(f'AMDB registration disagrees with the module ID for {name}')
        registry[name] = records
    return registry


def module_evidence(directory, registry):
    evidence = {}
    for name, (mid, library, prefix) in LIBRARIES.items():
        file = directory / library
        symbols = [f'{prefix}_get_static_properties', f'{prefix}_init']
        data = file.read_bytes() if file.is_file() else b''
        evidence[name] = {'mid': mid, 'library': library, 'file_present': bool(data), 'registrations': registry.get(name, []),
                          'captured_entrypoints': [symbol for symbol in symbols if symbol.encode() + b'\x00' in data]}
    return evidence


def markdown(export):
    lines = ['# AudioReach graph export', '', 'The JSON records PAL selectors, numeric key vectors, subgraph variants, module and'
             ' instance IDs, data and control links, and calibration offsets and lengths in the named ACDB.']
    lines += ['', '## PAL routing', '']
    for name, device in export['pal']['devices'].items():
        backend = device.get('back_end_name', 'unlisted')
        lines.append(f'- `{name}` uses `{backend}`, {device.get("channels", "?")} channels, '
                     f'{device.get("samplerate", "?")} Hz, {device.get("bit_width", "?")} bits.')
        for stream, values in device['usecases'].items():
            ec = values['effective_ec_enable']
            if ec is not None:
                lines.append(f'  - `{stream}` has effective `ec_enable={ec}`. The JSON lists custom overrides.')
        if device['ec_rx_devices']:
            lines.append(f'  - EC RX devices include `{", ".join(device["ec_rx_devices"])}`.')
        if 'ext_ec_ref_enabled' in device:
            lines.append(f'  - `ext_ec_ref_enabled={device["ext_ec_ref_enabled"]}` selects the internal reference '
                         'when EC is enabled and the selected graph wires it.' if device['ext_ec_ref_enabled'] == '0' else
                         f'  - `ext_ec_ref_enabled={device["ext_ec_ref_enabled"]}`.')
    lines += ['', '## Topology and parse coverage', '',
              '| ACDB | Key-vector rows | Selected vectors | Selected subgraph references | SPF structures | Calibration rows |',
              '|---|---:|---:|---:|---:|---:|']
    for db in export['databases']:
        c = db['coverage']
        pc = lambda k: f'{c[k]["parsed"]}/{c[k]["total"]} ({c[k]["percent"]}%)'
        lines.append(f'| `{db["name"]}` | {pc("key_vectors")} | {c["selected_vectors"]} | {pc("subgraph_references")} |'
                     f' {pc("spf_structures")} | {sum(map(len, db["calibration"].values()))} |')
    lines += ['', 'Coverage counts structured records. The denominator for SPF is every block in the selected definitions. '
              'Opaque optional properties and calibration bytes are indexed by offset and length.', '',
              '| ACDB | Module | MID | Subgraph / instance IDs |', '|---|---|---|---|']
    for db in export['databases']:
        hits = {}
        for definition in db['definitions'].values():
            for module in definition['modules']:
                if module['name'] in ('SP_RX', 'SP_TX', 'FFECNS', 'SMECNS-v2', 'PLACEHOLDER_DECODER'):
                    hits.setdefault((module['name'], module['mid']), set()).add((definition['id'], module['iid']))
        for (name, mid), pairs in sorted(hits.items()):
            text = ', '.join(f'`{sg:#x}/{iid:#x}`' for sg, iid in sorted(pairs))
            lines.append(f'| `{Path(db["name"]).name}` | {name} | `{mid:#010x}` | {text} |')
    lines += ['', '## Speaker protection and echo-reference links', '',
              'The selected EC subgraph determines the internal reference wiring. The JSON records each data and control link, '
              'including additional inputs on multi-input EC graphs.', '']
    for db in export['databases']:
        definitions = db['definitions'].values()
        peers = {module['iid']: module['name'] for definition in definitions for module in definition['modules']
                 if module['name'] in ('SP_TX', 'SP_RX')}
        links = sorted({(link['source'], link['source_port'], link['destination'], link['destination_port'])
                        for definition in definitions for link in definition['control_links']
                        if {peers.get(link['source']), peers.get(link['destination'])} == {'SP_TX', 'SP_RX'}})
        for source, source_port, dest, dest_port in links:
            lines.append(f'- `{Path(db["name"]).name}` links {peers[source]} `{source:#x}:{source_port:#x}` '
                         f'to {peers[dest]} `{dest:#x}:{dest_port:#x}` on control ports.')
    lines += ['', '## Compressed stream decoder', '',
              'The PAL compressed RX stream profile selects key vectors that include the compressed playback stream. '
              'The placeholder decoder implementation is selected at runtime.', '',
              '| ACDB | Subgraph | Upstream IID and port | Decoder IID | PCM_CNV IID and port |', '|---|---|---|---|---|']
    for db in export['databases']:
        refs = {ref for graph in db['graphs'] if 'compressed-playback' in graph['classes'] for ref in graph['definitions']}
        rows = set()
        for ref in refs:
            definition = db['definitions'][ref]
            for module in definition['modules']:
                if module['name'] != 'PLACEHOLDER_DECODER':
                    continue
                iid = module['iid']
                cnv = {m['iid'] for m in definition['modules'] if m['name'] == 'PCM_CNV'}
                inputs = {(edge['source'], edge['source_port']) for edge in definition['data_links'] if edge['destination'] == iid}
                outputs = {(edge['destination'], edge['destination_port']) for edge in definition['data_links']
                           if edge['source'] == iid and edge['destination'] in cnv}
                rows.update((definition['id'], source, source_port, iid, dest, dest_port)
                            for source, source_port in inputs for dest, dest_port in outputs)
        for sg, source, source_port, iid, dest, dest_port in sorted(rows):
            lines.append(f'| `{Path(db["name"]).name}` | `{sg:#x}` | `{source:#x}:{source_port:#x}` | `{iid:#x}` | '
                         f'`{dest:#x}:{dest_port:#x}` |')
    lines += ['', '| Module | MID | Captured library | CAPI entry points | Firmware AMDB records |', '|---|---|---|---:|---:|']
    for name, module in export['libraries'].items():
        mid = f'`{module["mid"]:#010x}`' if module['mid'] is not None else 'unverified'
        present = f'`{module["library"]}`' if module['file_present'] else 'unavailable'
        lines.append(f'| {name} | {mid} | {present} | {len(module["captured_entrypoints"])} | {len(module["registrations"])} |')
    lines += ['', 'The firmware records match both the library filename and its CAPI tag pointer. The JSON includes the record '
              'offsets. Runtime module loading on the target audio process domain remains to be qualified. '
              '[AudioReach AMDB record layout](https://github.com/AudioReach/audioreach-engine/blob/master/fwk/spf/amdb/core/inc/amdb_autogen_def.h) '
              '· [Linux AudioReach module IDs](https://github.com/torvalds/linux/blob/master/sound/soc/qcom/qdsp6/audioreach.h)', '']
    return '\n'.join(lines)


def self_test():
    blob, _, _ = SPE.synthetic_acdb()
    acdb = SPE.Acdb(blob)
    rows = list(acdb.graph_rows())
    assert len(rows) == 3 and acdb.find_graph(SPE.VI_GKV) == rows[0][1:]
    vi = graph_links(acdb, rows[0][1])
    assert vi == {SPE.SG_VI: []}
    shape, recognized = topology(acdb, rows[0][2], SPE.SG_VI)
    assert recognized == 2 and (0x10001110, 0x40ee) in {(m['mid'], m['iid']) for m in shape['modules']}
    data = calibration(acdb, {SPE.SG_VI})
    assert len(data[SPE.SG_VI]) == 2
    assert data[SPE.SG_VI][0]['keys'] == {0xA4000000: 15}
    first = data[SPE.SG_VI][1]['parameters'][0]
    assert first['size'] == 8 and first['offset'] > acdb.at('POOL')
    empty = ET.fromstring('<root/>')
    report = export_database('synthetic', blob, read_pal(empty, empty))
    assert report['coverage']['key_vectors']['parsed'] == 3
    assert any('SP_TX' in graph['classes'] for graph in report['graphs'])
    broken = bytearray(blob)
    start = acdb.at('GKVL')
    broken[start + 4:start + 8] = b'\xff' * 4
    try:
        list(SPE.Acdb(broken).graph_rows())
    except SPE.AcdbError:
        pass
    else:
        raise AssertionError('truncated graph table accepted')
    with tempfile.TemporaryDirectory() as scratch:
        directory = Path(scratch)
        mid, library, tag = LIBRARIES['AAC_DEC']
        strings = library.encode() + b'\x00' + tag.encode() + b'\x00'
        record = struct.pack('<5I', 3, mid, 1, 0x1000, 0x1000 + len(library) + 1)
        elf = bytearray(52)
        elf[:6] = b'\x7fELF\x01\x01'
        struct.pack_into('<I', elf, 28, 52)
        struct.pack_into('<HH', elf, 42, 32, 2)
        for va, data in ((0x1000, strings), (0x2000, record)):
            elf.extend(struct.pack('<8I', 1, 0, va, va, len(data), len(data), 0, 4))
        (directory / 'adsp.mdt').write_bytes(elf)
        (directory / 'adsp.b00').write_bytes(strings)
        (directory / 'adsp.b01').write_bytes(record)
        parsed = firmware_registry(directory)
        assert parsed['AAC_DEC'] == [{'mid': mid, 'revision': 1, 'type': 3, 'file': 'adsp.b01', 'offset': 0}]
        assert parsed['FLAC_DEC'] == []
    print('PASS graph-export self-test: 11 checks')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--archive', type=Path, help='rooted local acdbdata.tgz with Mi and Sun MTP members')
    parser.add_argument('--member', action='append', help='export this ACDB member instead of the default Mi and Sun MTP members')
    parser.add_argument('--resourcemanager', type=Path)
    parser.add_argument('--key-manager', type=Path, help='local ODM usecaseKvManager.xml')
    parser.add_argument('--modules', type=Path, help='local captured DSP module directory')
    parser.add_argument('--firmware', type=Path, help='local adsp.mdt and its split ELF segments for registry evidence')
    parser.add_argument('--out', type=Path, help='private directory for GRAPH-EXPORT.md and GRAPH-EXPORT.json')
    parser.add_argument('--self-test', action='store_true')
    args = parser.parse_args()
    if args.self_test:
        self_test()
        return 0
    if not all((args.archive, args.resourcemanager, args.key_manager, args.modules, args.out)):
        parser.error('archive, resourcemanager, key-manager, modules and out are required')
    try:
        pal = read_pal(ET.parse(args.resourcemanager).getroot(), ET.parse(args.key_manager).getroot())
        with tarfile.open(args.archive) as archive:
            databases = []
            for name in args.member or MEMBERS:
                member = archive.getmember(name)
                if not member.isfile():
                    raise SPE.AcdbError(f'{name} is not a regular archive member')
                with archive.extractfile(member) as stream:
                    databases.append(export_database(name, stream.read(), pal))
        registry = firmware_registry(args.firmware) if args.firmware else {}
        exported = {'schema': 1, 'key_names': KEY_NAMES, 'pal': pal, 'databases': databases,
                    'libraries': module_evidence(args.modules, registry)}
        args.out.mkdir(parents=True, exist_ok=True)
        (args.out / 'GRAPH-EXPORT.json').write_text(json.dumps(exported, indent=2) + '\n')
        (args.out / 'GRAPH-EXPORT.md').write_text(markdown(exported))
    except (OSError, KeyError, TypeError, ValueError, SPE.AcdbError, tarfile.TarError, ET.ParseError) as exc:
        print(f'Error: {exc}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
