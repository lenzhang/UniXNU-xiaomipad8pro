#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Derive the IONetworkingFamily-188 form of IONetworkInterface.h from the kext SDK's copy (docs/drivers/wifi-awdl.md).

    sync-ionetworkinterface-188.py SDK_INC_NET_PIANO OUT_DIR

The SDK's header (public IONetworkingFamily) declares IONetworkInterface's reserved virtual slots 5..15 unused. In macOS 27.3's
IONetworkingFamily (-188) slots 5..10 are __PRIVATE_SPI__ virtuals and only 11..15 are still reserved: the kernel collection
exports `_RESERVEDIONetworkInterface11..15` and no 5..10 (checked against kc273-mac17j.bin: IOEthernetInterface's vtable is the
346 slots 0..345, IONetworkInterface's slots 319..324 are the six below). A subclass of IOEthernetInterface compiled against the
SDK header carries references to the five-to-ten reserved stubs that the collection does not define, so it cannot link; with the
real declarations its vtable names the family's own methods. The names, argument types and slot order are the 27.3 symbols
(`__ZN18IONetworkInterface{24configureOutputPullModelEjjjjj, 27configureInputPacketPollingEjj, 23reportDataTransferRatesEyyyy,
20dequeueOutputPacketsEjPP6__mbufS2_PjPy, 36dequeueOutputPacketsWithServiceClassEj18IOMbufServiceClassPP6__mbufS3_PjPy,
18enqueueInputPacketEP6__mbufP11IOMbufQueuej}`); return types are not part of an Itanium name and the kext never calls these
through the vtable (PianoWifiEthernet.cpp reaches them by their exported names), so they are IOReturn / UInt32 by convention.
Only the OUT_DIR copy changes; the SDK is left as is (its digests are verified by checked_sdk). Exit 1 if the SDK header is not
in the expected form.
"""
import re
import sys
from pathlib import Path

DECLS = '''
    // IONetworkingFamily-188 (macOS 27.3): reserved slots 5..10 are __PRIVATE_SPI__ virtuals (tooling/k27/sync-ionetworkinterface-188.py).
public:
    virtual IOReturn configureOutputPullModel( UInt32 driverQueueDepth, UInt32 outputPullModelFlags, UInt32 outputQueuePoolCapacity,
                                               UInt32 outputQueuePoolBufferSize, UInt32 outputStartDelayTimeout );   // slot 5
    virtual IOReturn configureInputPacketPolling( UInt32 pollingFlags, UInt32 pollingArg );                          // slot 6
    virtual IOReturn reportDataTransferRates( UInt64 outputRate, UInt64 inputRate, UInt64 outputRateEffective,
                                              UInt64 inputRateEffective );                                          // slot 7
    virtual IOReturn dequeueOutputPackets( UInt32 maxCount, mbuf_t * head, mbuf_t * tail, UInt32 * packetCount,
                                           UInt64 * totalBytes );                                                   // slot 8
    virtual IOReturn dequeueOutputPacketsWithServiceClass( UInt32 maxCount, IOMbufServiceClass serviceClass, mbuf_t * head,
                                                           mbuf_t * tail, UInt32 * packetCount, UInt64 * totalBytes ); // slot 9
    virtual UInt32   enqueueInputPacket( mbuf_t packet, IOMbufQueue * queue, UInt32 flags );                         // slot 10
'''


def main():
    src = Path(sys.argv[1]) / 'IOKit/network/IONetworkInterface.h'
    out = Path(sys.argv[2]) / 'IOKit/network/IONetworkInterface.h'
    text = src.read_text()
    pattern = re.compile(r'^[ \t]*OSMetaClassDeclareReservedUnused\(\s*IONetworkInterface,\s*(\d+)\);[ \t]*\n', re.M)
    found = [(m.start(), m.end(), int(m.group(1))) for m in pattern.finditer(text)]
    if [n for _, _, n in found] != list(range(5, 16)):
        sys.exit(f'{src}: expected reserved-unused slots 5..15, found {[n for _, _, n in found]}')
    first, last = found[0], found[5]
    new = text[:first[0]] + DECLS + text[last[1]:]
    # IOMbufServiceClass is a global type in the family's header (mangled 18IOMbufServiceClass); a plain enum stands for it
    new = new.replace('struct IOMbufQueue;', 'struct IOMbufQueue;\nenum IOMbufServiceClass : UInt32 { kIOMbufServiceClassUnspecified = 0 };', 1)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(new)
    print(f'sync-ionetworkinterface-188: {out} (slots 5..10 real virtuals, 11..15 reserved)')


if __name__ == '__main__':
    main()
