# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Row N17: the network file systems and their libraries in row 34's synthetic stock collection. No Apple bytes."""

import importlib.util
from pathlib import Path
import sys

TESTS = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(TESTS / 'row34')]

import row34_fixture as row34

SMBFS, NFS, AUTOFS = ROOTS = ('com.apple.filesystems.smbfs', 'com.apple.filesystems.nfs', 'com.apple.filesystems.autofs')
TRIGGERS, COMPRESSION = 'com.apple.kext.triggers', 'com.apple.kec.Compression'
CORECRYPTO, ANALYTICS = 'com.apple.kec.corecrypto', 'com.apple.iokit.CoreAnalyticsFamily'
ADDED = {*ROOTS, TRIGGERS, COMPRESSION}     # what the three bring: corecrypto and CoreAnalyticsFamily were kept before
# OSBundleLibraries between executables in the 27.3 mac17j collection (26C5035r).
LIBRARIES = {CORECRYPTO: (), ANALYTICS: (), TRIGGERS: (), COMPRESSION: (CORECRYPTO,), AUTOFS: (TRIGGERS,),
             NFS: (CORECRYPTO, TRIGGERS), SMBFS: (ANALYTICS, COMPRESSION, CORECRYPTO, TRIGGERS)}
# As in mac17j: nfs, smbfs and triggers lie one after the other below udf, under the replacement kernel's text, unaligned in
# their pages. autofs and Compression lie below it.
EXEC = {CORECRYPTO: 0x90000, ANALYTICS: 0x91000, COMPRESSION: 0x92000, AUTOFS: 0x93800,
        NFS: 0xdc120, SMBFS: 0xdd700, TRIGGERS: 0xdf150}
CODE_SIZE = {CORECRYPTO: 0x1000, ANALYTICS: 0x1000, COMPRESSION: 0x1000, AUTOFS: 0x800, NFS: 0x15d4, SMBFS: 0x16ec, TRIGGERS: 0x6d4}
UNDER = (NFS, SMBFS, TRIGGERS, row34.UDF, row34.WEBDAV)
TEXT = (0xdc000, 0x8000)                    # the linked kernel's text, over all five
# Compression calls the kernel directly, without a pointer (the reference's note on its move, 219fb8a00). Offset in its code.
DIRECT_CALL = 0x80

row34.LIBRARIES.update(LIBRARIES)
row34.EXEC.update(EXEC)
row34.CODE_SIZE.update(CODE_SIZE)
row34.ORDER.extend(LIBRARIES)

spec = importlib.util.spec_from_file_location('row34_relocate', TESTS / 'row34/test-relocate.py')
relocate = importlib.util.module_from_spec(spec)
spec.loader.exec_module(relocate)


def stock(**options):
    call = 0x94000000 | (0xd0000 - EXEC[COMPRESSION] - DIRECT_CALL) // 4
    poke = {} if COMPRESSION in options.get('leave_out', ()) else {EXEC[COMPRESSION] + DIRECT_CALL: call}
    return row34.stock(poke=poke, **options)
