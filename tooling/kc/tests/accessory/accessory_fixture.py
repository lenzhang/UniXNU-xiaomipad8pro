# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""The synthetic stock collection of row 34 with more metadata rows. No Apple bytes."""

from pathlib import Path
import plistlib
from struct import pack_into, unpack_from
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'row34'))
from row34_fixture import HID, KPI, L2TP, PPP, TOOLS, owned, run, stock
from fileset_kc import Kernelcache
from kc_layout import prelink_info

NO_EXECUTABLE = 0x7fffffffffffffff    # kOSKextCodelessKextLoadAddr, libkern/OSKextLibPrivate.h
INFO = 0x100000


def stock_with(*rows):
    data = bytearray(stock())
    info = prelink_info(Kernelcache(bytes(data)))
    info['_PrelinkInfoDictionary'] += rows
    blob = plistlib.dumps(info)
    at = data.index(b'__info\0') + 32 + 8    # section_64: names, address, then size
    assert unpack_from('<I', data, at + 8)[0] == INFO
    pack_into('<Q', data, at, len(blob))
    owned.put(data, INFO, blob)
    return bytes(data)
