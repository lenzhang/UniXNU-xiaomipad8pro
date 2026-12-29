# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Small synthetic APFS metadata for the offline reader. No formatter or mount."""
import struct
import uuid

from tooling.persist.volumes import system_disk as sd
from tooling.persist.volumes.build_volumes import UUID

P = sd.PAGE
tools = sd.volume_tools()


def obj(block, kind):
    buf = bytearray(P)
    struct.pack_into('<QQI', buf, 8, block, 1, kind)
    return buf


def tree(block, entries=None):
    leaf = obj(block, 2)
    struct.pack_into('<H', leaf, 32, 1 if entries is None else 5)
    struct.pack_into('<H', leaf, 42, 128)
    if entries is not None:
        struct.pack_into('<II', leaf, P - 32, 16, 16)
        tools.write_leaf(leaf, entries)
    else:
        struct.pack_into('<HH', leaf, 44, 0, P - 224)
    return leaf


def mapping(block):
    omap = obj(block, 11)
    struct.pack_into('<Q', omap, 48, block + 1)
    return omap


def container(version, roles='SDBV', used=128, count=512):
    # Descriptor ring 1..8, data ring 9..16, IP bitmap ring 17..20,
    # internal pool 21..36. Each volume has five metadata pages and one data page.
    sb = obj(1, 1)
    sb[32:36] = b'NXSB'
    struct.pack_into('<QQIIQQIIIIIIQQQI', sb, 88, 400, 2, 8, 8, 1, 9, 2, 2, 0, 2, 0, 2, 50, 37, 51, 0)
    struct.pack_into('<I', sb, 180, 4)
    cpm = obj(1, 12)
    struct.pack_into('<II', cpm, 32, 1, 2)
    for i in range(2):
        struct.pack_into('<I12xQQ', cpm, 48 + i*40, P, 50+i, 9+i)
    sm = obj(50, 5)
    struct.pack_into('<I', sm, 36, 32768)
    struct.pack_into('<IIQI', sm, 64, 1, 0, count-used, 480)
    struct.pack_into('<Q', sm, 480, 21)
    struct.pack_into('<QI4xQQ', sm, 152, 16, 1, 17, 21)
    struct.pack_into('<HHIII', sm, 320, 1, 3, 400, 408, 416)
    struct.pack_into('<HHHH', sm, 416, 65535, 2, 3, 65535)
    cib = obj(21, 7)
    struct.pack_into('<IQQIIQ', cib, 36, 1, 1, 0, count, count-used, 22)
    pages = {0: sb, 1: cpm, 2: sb, 9: sm, 10: obj(51, 17), 21: cib, 37: mapping(37)}
    entries = []
    for i, role in enumerate(roles):
        oid, start, root = 60+i, 40+i*8, 100+i
        struct.pack_into('<Q', sb, 184+8*i, oid)
        entries.append((oid, 1, 0, P, start))
        apsb = obj(oid, 13)
        struct.pack_into('<I', apsb, 36, i)
        struct.pack_into('<Q', apsb, 88, 6)
        struct.pack_into('<QQQQ', apsb, 128, start+1, root, start+3, start+4)
        struct.pack_into('<Q', apsb, 264, 1)
        struct.pack_into('<H', apsb, 964, tools.ROLES[role])
        label = {'D': 'Data', 'B': 'Preboot', 'V': 'VM', 'H': 'Hardware', 'X': 'xART'}.get(role)
        identity = UUID[label] if label else str(uuid.uuid5(uuid.NAMESPACE_OID, version))
        apsb[240:256] = uuid.UUID(identity).bytes
        if role in 'SD':
            tools.set_group(apsb, uuid.UUID(UUID['Data']))
        fs, ext = tree(root), tree(start+3)
        for node, key, value in [(fs, 8 << 60, (P, start+6)), (ext, (2 << 60) | (start+6), (1, 0))]:
            struct.pack_into('<I', node, 36, 1)
            struct.pack_into('<HHHH', node, 56, 0, 8, 16, 16)
            struct.pack_into('<Q', node, 184, key)
            struct.pack_into('<QQ', node, P-56, *value)
        for j, data in enumerate((apsb, mapping(start+1), tree(start+2, [(root, 1, 0, P, start+5)]),
                                  ext, tree(start+4), fs)):
            pages[start+j] = data
    pages[38] = tree(38, entries)
    result = {k: bytes(tools.seal(v)) for k, v in pages.items()}
    result[17] = b'\x03' + bytes(P-1)
    result[22] = ((1 << used)-1).to_bytes(P, 'little')
    for i, role in enumerate(roles):
        result[46+i*8] = (version + role).encode().ljust(P, b'.')
    return result
