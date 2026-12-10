#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check a host-side transcript of AudioReach commands and simulated acknowledgments.

Each transaction contains packet_hex and an ack object. Out-of-band commands
also need oob_hex with the exact staged bytes. The transcript and any private
calibration inputs stay local. This tool has no device or transport access.
"""
import argparse
from collections import defaultdict
from dataclasses import dataclass
import json
from pathlib import Path
import struct
import sys

APM, PRM, AMDB, ADSP = 1, 2, 3, 2
OPEN, PREPARE, START, STOP, CLOSE, FLUSH, SET, GET = range(0x01001000, 0x01001008)
MAP, UNMAP = 0x0100100C, 0x0100100D
PRM_REQUEST, PRM_RELEASE = 0x0100100F, 0x01001010
LOAD, SPF_STATE, UNLOAD = 0x01001020, 0x01001021, 0x01001022
WRITE, READ = 0x0400100A, 0x0400100B
MEDIA_FORMAT, EOS = 0x04001001, 0x04001002
CONTAINERS, SUBGRAPHS, MODULES, MOD_PROPS, DATA_LINK, SG_LIST = range(0x08001000, 0x08001006)
CTRL_LINK, LINK_INTENTS, PORT_COUNTS = 0x08001061, 0x08001062, 0x08001015
WR_SH, RD_SH = 0x07001000, 0x07001001
PLACEHOLDER_DECODER, REAL_MODULE_PARAM = 0x07001009, 0x0800100B
PCM_FORMAT, AAC_FORMAT, FLAC_FORMAT = 0x09001000, 0x09001001, 0x09001004


class Invalid(ValueError):
    pass


def require(condition, message):
    if not condition:
        raise Invalid(message)


def align(value, boundary):
    return (value + boundary - 1) & -boundary


class Reader:
    def __init__(self, data):
        self.data = memoryview(data)
        self.pos = 0

    def take(self, size):
        require(0 <= size <= self.remaining, 'payload extends beyond its containing record')
        start = self.pos
        self.pos += size
        return self.data[start:self.pos]

    def words(self, count):
        return struct.unpack(f'<{count}I', self.take(4 * count))

    def word(self):
        return self.words(1)[0]

    def records(self, count, minimum):
        require(count <= self.remaining // minimum, 'record count exceeds payload bounds')
        return range(count)

    @property
    def remaining(self):
        return len(self.data) - self.pos


@dataclass(frozen=True)
class Packet:
    opcode: int
    source: int
    dest: int
    token: int
    payload: memoryview


def packet(data, max_packet):
    r = Reader(data)
    hdr, domains, source, dest, token, opcode = r.words(6)
    header_size, size = ((hdr >> 4) & 15) * 4, hdr >> 8
    require(hdr & 15 == 0 and 24 <= header_size <= size == len(data) <= max_packet, 'invalid GPR header or packet length')
    require(domains & 0xffff == 0x0302 and source and dest, 'expected a routable APPS to ADSP packet')
    return Packet(opcode, source, dest, token, memoryview(data)[header_size:])


def address(low, high):
    require(high < 16, 'address is outside the 36-bit AudioReach address field')
    return low | (high << 32)


def span(start, size, alignment):
    require(size > 0 and start % alignment == 0 and (start & 0xffffffff) + size <= 1 << 32,
            'empty, unaligned or overflowing DMA span')
    return start, start + size


def contains(regions, lo, hi):
    return any(start <= lo < hi <= end for start, end in regions)


def properties(r):
    result = {}
    for _ in r.records(r.word(), 8):
        pid, size = r.words(2)
        result[pid] = r.take(size)
    return result


def parameters(payload):
    r = Reader(payload)
    while r.remaining:
        require(r.pos % 8 == 0, 'misaligned APM parameter header')
        iid, pid, size, _ = r.words(4)
        yield iid, pid, r.take(size)
        # The final parameter body may be exact length. Internal headers
        # start on an eight-byte boundary regardless of how size is counted.
        if r.remaining:
            r.take(align(r.pos, 8) - r.pos)


@dataclass(frozen=True)
class Module:
    mid: int
    sg: int
    container: int


@dataclass
class Topology:
    subgraphs: set
    modules: dict
    data_links: list
    control_links: list
    port_counts: dict


def graph(payload):
    sgs, containers, modules = set(), set(), {}
    data_links, control_links, ports = [], [], {}
    for iid, pid, body in parameters(payload):
        require(iid == APM, 'GRAPH_OPEN parameter is not addressed to APM')
        r = Reader(body)
        if pid in (SUBGRAPHS, CONTAINERS, MOD_PROPS):
            for _ in r.records(r.word(), 8):
                ident = r.word()
                props = properties(r)
                if pid == MOD_PROPS and PORT_COUNTS in props:
                    ports[ident] = Reader(props[PORT_COUNTS]).words(2)
                elif pid in (SUBGRAPHS, CONTAINERS):
                    ids = sgs if pid == SUBGRAPHS else containers
                    require(ident and ident not in ids, 'zero or duplicate graph/container ID')
                    ids.add(ident)
        elif pid == MODULES:
            for _ in r.records(r.word(), 12):
                sg, con, count = r.words(3)
                for _ in r.records(count, 8):
                    mid, inst = r.words(2)
                    require(mid and inst > AMDB and inst not in modules, 'zero, reserved or duplicate module IID')
                    modules[inst] = Module(mid, sg, con)
        elif pid in (DATA_LINK, CTRL_LINK):
            for _ in r.records(r.word(), 16 if pid == DATA_LINK else 20):
                link = r.words(4)
                if pid == DATA_LINK:
                    data_links.append(link)
                else:
                    props = properties(r)
                    if LINK_INTENTS in props:
                        p = Reader(props[LINK_INTENTS])
                        p.take(4 * p.word())
                    control_links.append(link)
    require(sgs and containers and modules, 'GRAPH_OPEN is missing topology declarations')
    require(all(m.sg in sgs and m.container in containers for m in modules.values()), 'module references an undeclared container or subgraph')
    return Topology(sgs, modules, data_links, control_links, ports)


class Catalog:
    def __init__(self, exported=None, database=None):
        self.mids = defaultdict(set)
        self.sizes = defaultdict(set)
        self.libraries = {}
        if not exported:
            return
        require(exported['schema'] == 1, 'unsupported graph export schema')
        db = next((d for d in exported['databases'] if database in (d['name'], Path(d['name']).name)), None)
        require(db is not None, 'requested ACDB source was not in the export')
        for value in db['definitions'].values():
            for module in value['modules']:
                self.mids[(module['subgraph'], module['iid'])].add(module['mid'])
        for sg, rows in db['calibration'].items():
            for row in rows:
                for param in row['parameters']:
                    self.sizes[(int(sg), param['iid'], param['pid'])].add(param['size'])
        self.libraries = {row['mid']: row['library'] for row in exported['libraries'].values()
                          if row['mid'] is not None and row['file_present'] and len(row['captured_entrypoints']) >= 2}

    def validate_module(self, iid, module):
        known = self.mids.get((module.sg, iid))
        require(not known or module.mid in known, f'IID {iid:#x} has a different MID in the ACDB subgraph')
        return bool(known)


def media_format(body, pcm_param=False):
    r = Reader(body)
    _, fmt, bytes_ = r.words(3)
    if pcm_param and fmt == PCM_FORMAT and bytes_ == r.remaining + 16:
        # q6apm and PianoAudio include the module parameter header in
        # the PCM SET_CFG length. The direct data command does not.
        bytes_ -= 16
    fmt_data = Reader(r.take(bytes_))
    if fmt == PCM_FORMAT:
        _, _, _, _, _, _, channels = struct.unpack('<I6H', fmt_data.take(16))
        fmt_data.take(channels)
    elif fmt == AAC_FORMAT:
        _, _, _, pce_bits, _ = struct.unpack('<4HI', fmt_data.take(12))
        fmt_data.take((pce_bits + 7) // 8)
    elif fmt == FLAC_FORMAT:
        _, _, min_block, max_block, _, min_frame, max_frame = struct.unpack('<4H3I', fmt_data.take(20))
        require((not max_block or min_block <= max_block) and (not max_frame or min_frame <= max_frame),
                'FLAC minimum frame/block size exceeds its maximum')


def config_shape(pid, body):
    """Known parameter shapes with dependent array sizes."""
    r = Reader(body)
    if pid == 0x08001024:  # MFC: sample rate, bit width, count, u16 channel types.
        _, fmt = r.words(2)
        channels = fmt >> 16
        if channels != 0xffff:  # inherit the input layout
            r.take(2 * channels)
    elif pid == 0x08001008:  # PCM output format with an inner media-format length.
        _, _, size = r.words(3)
        fmt = Reader(r.take(size))
        fields = struct.unpack('<8H', fmt.take(16))
        fmt.take(fields[7])
    elif pid == 0x0800100C:
        media_format(body, pcm_param=True)
    elif pid == 0x0800101B:  # TDM interface.
        fields = r.words(7)
        mask, slots, width = fields[3], fields[4] & 0xffff, fields[4] >> 16
        require(0 < slots <= 32 and 0 < width <= 32 and mask and mask < (1 << slots), 'TDM slot mask/width exceeds frame geometry')
    elif pid == 0x08001017:  # hardware endpoint media format
        r.take(12)
    elif pid == 0x08001063:  # codec DMA interface
        r.take(12)
    elif pid == 0x10001FA7:  # SP_RX Re25
        version, channels = struct.unpack('<2H', r.take(4))
        if version == 0:
            r.take(8 * channels)
    else:
        return False
    return True


class Validator:
    def __init__(self, document, catalog):
        self.catalog = catalog
        self.max_packet = document.get('max_packet', 512)
        require(24 <= self.max_packet <= 0xffffff, 'invalid negotiated GPR capacity')
        self.allowed = [span(address(lo, hi), size, 4096) for lo, hi, size in document['dma_windows']]
        self.registered = {int(mid): lib for mid, lib in document.get('registered_modules', {}).items()}
        for mid, library in self.registered.items():
            require(catalog.libraries.get(mid) == library, f'AMDB registration is missing captured library evidence for {mid:#x}')
        self.modules, self.states, self.links = {}, {}, {}
        self.mappings, self.streams, self.loaded = {}, {}, {}
        self.qualified = False
        self.notes = set()
        self.captured_modules = set()
        self.captured_parameters = set()
        # A few stock graphs name a peer from a later OPEN. Index the proposed
        # graphs for that purpose, but require the peer to be open before START.
        self.planned = set()
        for item in document['transactions']:
            pkt = packet(bytes.fromhex(item['packet_hex']), self.max_packet)
            if pkt.opcode == OPEN:
                _, _, handle, size = Reader(pkt.payload).words(4)
                raw = bytes.fromhex(item.get('oob_hex', '')) if handle else pkt.payload[16:]
                require(len(raw) == size or handle, 'in-band APM length or addressing is inconsistent')
                # When the OOB byte count cannot match, the mapped range
                # and staging checks report the first violation on replay.
                if handle and len(raw) != size:
                    continue
                self.planned.update(graph(raw).modules)

    def mapped(self, where, size, handle, alignment):
        lo, hi = span(where, size, alignment)
        require(handle in self.mappings and contains(self.mappings[handle], lo, hi), 'DMA span is outside its acknowledged map')
        return lo, hi

    def apm_payload(self, wire, staged):
        r = Reader(wire)
        lo, hi, handle, size = r.words(4)
        require(size, 'empty APM payload')
        if handle:
            self.mapped(address(lo, hi), size, handle, 32)
            require(size % 4 == 0 and len(staged) == size and not r.remaining,
                    'out-of-band payload length/alignment does not match staged bytes')
            return staged
        require(not (lo or hi or staged) and size == r.remaining, 'in-band APM length or addressing is inconsistent')
        return r.take(size)

    def open_graph(self, payload, ok):
        topo = graph(payload)
        require(not (topo.subgraphs & self.states.keys() or topo.modules.keys() & self.modules.keys()),
                'GRAPH_OPEN overlaps an active subgraph or module IID')
        modules = self.modules | topo.modules
        links = defaultdict(set)
        connected = defaultdict(set)
        for iid, m in topo.modules.items():
            if self.catalog.validate_module(iid, m):
                self.captured_modules.add((m.sg, iid, m.mid))
            require(m.mid not in self.registered or m.mid in self.loaded, 'GRAPH_OPEN uses a dynamic module before AMDB LOAD')
        require(topo.port_counts.keys() <= modules.keys(), 'port properties target an unknown IID')
        for table in (topo.data_links, topo.control_links):
            for a, ap, b, bp in table:
                require(ap and bp, 'connection uses reserved port zero')
                require(a in modules or b in modules, 'neither connection peer is open or declared in this graph')
                for source, target in ((a, b), (b, a)):
                    require(source in modules or source in self.planned, 'link references an unknown IID')
                    if source in topo.modules:
                        links[topo.modules[source].sg].add(target)
                if table is topo.data_links:
                    connected[a, 1].add(ap)
                    connected[b, 0].add(bp)
        for iid, limits in topo.port_counts.items():
            require(all(len(connected[iid, i]) <= max_ports for i, max_ports in enumerate(limits)),
                    'data links exceed a module’s declared port count')
        if ok:
            self.modules.update(topo.modules)
            self.states.update((sg, 'open') for sg in topo.subgraphs)
            self.links.update((sg, links[sg]) for sg in topo.subgraphs)

    def graph_control(self, op, payload, ok):
        subgraphs = set()
        for iid, pid, body in parameters(payload):
            require(iid == APM, 'graph command parameter is not addressed to APM')
            if pid != SG_LIST:
                continue
            r = Reader(body)
            subgraphs.update(r.word() for _ in r.records(r.word(), 4))
        require(subgraphs and subgraphs <= self.states.keys(), 'graph control references an unopened subgraph')
        for sg in subgraphs:
            state = self.states[sg]
            if op == START:
                require(state in ('prepared', 'stopped') and self.links[sg] <= self.modules.keys(),
                        'START before PREPARE or before opening the connection peer')
            elif op in (PREPARE, CLOSE):
                require(state != 'started', 'PREPARE/CLOSE would change a running subgraph')
        if not ok:
            return
        for sg in subgraphs:
            if op == CLOSE:
                del self.states[sg], self.links[sg]
                self.modules = {iid: m for iid, m in self.modules.items() if m.sg != sg}
            elif op == STOP:
                self.states[sg] = 'stopped'
                self.streams = {h: sgs - {sg} for h, sgs in self.streams.items()}
            elif op != FLUSH:
                self.states[sg] = {PREPARE: 'prepared', START: 'started'}[op]

    def config(self, op, dest, payload):
        if op in (SET, GET):
            require(dest == APM or dest in self.modules, 'SET_CFG/GET_CFG goes to an unopened destination')
        for iid, pid, body in parameters(payload):
            require(dest in (APM, PRM) or iid == dest, 'parameter target differs from GPR destination IID')
            if op in (PRM_REQUEST, PRM_RELEASE):
                require(iid == PRM and dest == PRM, 'PRM request does not target the resource manager')
                if pid in (0x0800102C, 0x0800102D):
                    r = Reader(body)
                    r.take(r.word() * (16 if op == PRM_REQUEST else 4))
                elif pid == 0x08001032:
                    Reader(body).word()
                continue
            require(iid in self.modules or iid == APM, f'parameter references unopened IID {iid:#x}')
            if op == SET and pid == REAL_MODULE_PARAM:
                mid = Reader(body).word()
                require(iid in self.modules and self.modules[iid].mid == PLACEHOLDER_DECODER and mid,
                        'decoder selection requires an open placeholder and a nonzero module ID')
                require(mid not in self.registered or mid in self.loaded, 'decoder selection precedes successful AMDB LOAD')
                continue
            if op == GET or config_shape(pid, body) or iid == APM:
                continue
            sg = self.modules[iid].sg
            known = self.catalog.sizes.get((sg, iid, pid))
            if known:
                require(any(len(body) in (size, align(size, 4), align(size, 8)) for size in known),
                        f'parameter {pid:#x} size disagrees with the ACDB entries for IID {iid:#x}')
                self.captured_parameters.add((sg, iid, pid))
            else:
                self.notes.add((self.modules[iid].mid, pid))

    def memory_map(self, wire, ack, ok):
        r = Reader(wire)
        pool_and_count, flags = r.words(2)
        count = pool_and_count >> 16
        require(count and not (flags & 1), 'unsupported virtual or empty physical DMA map')
        regions = []
        for _ in r.records(count, 12):
            lo, hi, size = r.words(3)
            region = span(address(lo, hi), size, 4096)
            require(size % 4096 == 0 and contains(self.allowed, *region), 'MEM_MAP names memory outside the supplied DMA window')
            regions.append(region)
        if ok:
            handle = ack.get('map_handle', 0)
            require(0 < handle <= 0xffffffff and handle not in self.mappings, 'no new map handle in the MEM_MAP reply')
            self.mappings[handle] = regions

    def data_buffer(self, pkt, ok):
        module = self.modules.get(pkt.dest)
        expected = WR_SH if pkt.opcode == WRITE else RD_SH
        require(module and module.mid == expected and self.states[module.sg] == 'started',
                'data command targets the wrong shared-memory endpoint or a graph that is not started')
        r = Reader(pkt.payload)
        lo, hi, handle, size = r.words(4)
        self.mapped(address(lo, hi), size, handle, 32)
        if pkt.opcode == WRITE:
            r.take(12)  # timestamp and flags
        mh = None
        if r.remaining:  # V2 metadata can be omitted or described in-/out-of-band.
            ml, mu, mh, count = r.words(4)
            if count and mh:
                self.mapped(address(ml, mu), count, mh, 4)
            elif count:
                require(not (ml or mu), 'unmapped metadata address')
                r.take(count)
        if ok:
            for active_handle in (handle, mh):
                if active_handle:
                    self.streams.setdefault(active_handle, set()).add(module.sg)

    def module_load(self, op, payload, ack, ok):
        r = Reader(payload)
        domain, _, count = r.words(3)
        require(domain in (0, ADSP) and count, 'AMDB request names another processing domain or no modules')
        mids = set()
        for _ in r.records(count, 12):
            mid, lo, hi = r.words(3)
            handle = lo | (hi << 32)
            require(mid in self.registered and mid not in mids, 'unknown or duplicate AMDB module')
            if op == LOAD:
                require(not handle and mid not in self.loaded, 'AMDB LOAD supplies a handle or reloads an active module')
            else:
                require(self.loaded.get(mid) == handle and not any(m.mid == mid for m in self.modules.values()),
                        'AMDB UNLOAD handle does not match or the module is still opened')
            mids.add(mid)
        if not ok:
            return
        if op == UNLOAD:
            for mid in mids:
                del self.loaded[mid]
        else:
            handles = {int(mid): handle for mid, handle in ack.get('module_handles', {}).items()}
            require(mids <= handles.keys() and all(0 < handles[mid] < (1 << 64) for mid in mids),
                    'AMDB LOAD reply lacks module handles')
            self.loaded.update((mid, handles[mid]) for mid in mids)

    def check(self, item):
        pkt = packet(bytes.fromhex(item['packet_hex']), self.max_packet)
        op, dest = pkt.opcode, pkt.dest
        staged = bytes.fromhex(item.get('oob_hex', ''))
        ack = item['ack']
        require(ack.get('token') == pkt.token and ack.get('opcode') == op, 'acknowledgment token or opcode does not match')
        status = ack['status']
        require(isinstance(status, int) and 0 <= status <= 0xffffffff, 'invalid acknowledgment status')
        ok = status == 0
        if op == SPF_STATE:
            require(dest == APM and not pkt.payload and not staged, 'malformed SPF readiness query')
            self.qualified = self.qualified or (ok and ack.get('state') == 1)
            return
        require(self.qualified, 'command precedes a positive SPF readiness response')
        if op in (WRITE, READ):
            require(not staged, 'unexpected out-of-band APM bytes on a data packet')
            self.data_buffer(pkt, ok)
        elif op in (MEDIA_FORMAT, EOS):
            require(not staged and dest in self.modules and self.modules[dest].mid == WR_SH,
                    'media format or EOS targets the wrong shared-memory endpoint')
            if op == MEDIA_FORMAT:
                media_format(pkt.payload)
            else:
                require(self.states[self.modules[dest].sg] == 'started', 'EOS targets a graph that is not started')
                Reader(pkt.payload).word()
        elif op in (MAP, UNMAP):
            require(dest == APM and not staged, 'memory command must go to APM')
            if op == MAP:
                self.memory_map(pkt.payload, ack, ok)
            else:
                handle = Reader(pkt.payload).word()
                require(handle in self.mappings and not self.streams.get(handle), 'UNMAP names an unknown or running DMA map')
                if ok:
                    del self.mappings[handle]
        elif op in (OPEN, PREPARE, START, STOP, CLOSE, FLUSH, SET, GET, PRM_REQUEST, PRM_RELEASE, LOAD, UNLOAD):
            payload = self.apm_payload(pkt.payload, staged)
            if op in (OPEN, PREPARE, START, STOP, CLOSE, FLUSH):
                require(dest == APM, 'graph command must go to APM')
                if op == OPEN:
                    self.open_graph(payload, ok)
                else:
                    self.graph_control(op, payload, ok)
            elif op in (LOAD, UNLOAD):
                require(dest == AMDB, 'module load/unload must go to AMDB')
                self.module_load(op, payload, ack, ok)
            else:
                self.config(op, dest, payload)
        else:
            raise Invalid(f'opcode {op:#010x} has no host safety model')


def validate(document, catalog):
    validator = Validator(document, catalog)
    for index, item in enumerate(document['transactions'], 1):
        try:
            validator.check(item)
        except (Invalid, KeyError) as error:
            raise Invalid(f'transaction {index}: {error}') from error
    require(validator.qualified, 'transcript contains no positive SPF readiness response')
    require(not (validator.states or validator.mappings or validator.loaded), 'transcript did not unwind graphs, mappings and module loads')
    return validator


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('transcript', type=Path)
    parser.add_argument('--export', type=Path, help='private GRAPH-EXPORT.json')
    parser.add_argument('--database', default='Mi_acdb_cal.acdb', help='ACDB name or basename to use as evidence')
    args = parser.parse_args()
    try:
        exported = json.loads(args.export.read_text()) if args.export else None
        document = json.loads(args.transcript.read_text())
        result = validate(document, Catalog(exported, args.database))
    except (OSError, ValueError, TypeError, KeyError, struct.error) as error:
        print(f'Error: {error}', file=sys.stderr)
        return 1
    print(f'PASS graph-aware GPR: {len(document["transactions"])} transactions, '
          f'{len(result.notes)} module/parameter pairs checked structurally')
    if exported:
        print(f'ACDB cross-check: {len(result.captured_modules)} module instances and '
              f'{len(result.captured_parameters)} calibration parameter sizes matched')
    return 0


if __name__ == '__main__':
    sys.exit(main())
