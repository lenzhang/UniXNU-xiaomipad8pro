#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 Leo Zhang.
"""Take the scans beside and after an association out of the drivers for tests/scan_leave_host.cpp.

    scan_leave_sources.py OUT_FILE [DIRECTORY]

DIRECTORY holds PianoWifi.cpp and PianoWifi80211.h (default: this tree's). What a tree from before W-645 does not have yet is left
out, and the same scenarios show what that tree does.
"""
import sys
from pathlib import Path

sys.dont_write_bytecode = True
from latewifi_sources import function, region  # noqa: E402

RADIO = (
    'bool radioStopping()',
    'bool scanPowerAvailable()',
    'void invalidateScanCache(IOService *owner, bool recover = false)',
    'WifiJoinRequest joinRequest()',
    ('extern "C" uint64_t piano_wifi_assoc_request_scan(uint64_t epoch, uint64_t channels)',
     'extern "C" uint64_t piano_wifi_assoc_request_scan(uint64_t epoch)'),
    'extern "C" void piano_wifi_assoc_scan_status(struct piano_wifi_scan_status *out)',
    'void settleFailedBgScan(uint64_t now)',
    ('void settleCutBgScan(uint64_t now, bool late, bool left = false)',),
    ('void cancelBgScan(uint64_t now, bool left = false)', 'void cancelBgScan(uint64_t now)'),
    '__attribute__((noinline)) void nameScanTurn(IOService *owner, uint64_t now, ScanList &scan, bool safe, bool idle)',
    '__attribute__((noinline)) void bgScanTurn(IOService *owner, uint64_t now, bool mayScan, bool safe, bool idle = false)',
    'void userStopScans()',
)
# A head of two lines: from its first line to the next function's.
NAMES = ('extern "C" uint64_t piano_wifi_assoc_request_scan_names(', 'extern "C" void piano_wifi_assoc_scan_status(')
FRONT = (
    'void PianoWifi80211::scanDoneTick(thread_call_param_t p, thread_call_param_t)',
    'void PianoWifi80211::postScanPublication(const piano_wifi_scan_status &scan)',
    'void PianoWifi80211::syncScanPublication()',
)


def main():
    if len(sys.argv) not in (2, 3):
        raise SystemExit(__doc__)
    tree = Path(sys.argv[2]) if len(sys.argv) == 3 else Path(__file__).resolve().parents[1]
    radio, front = ((tree / name).read_text() for name in ('PianoWifi.cpp', 'PianoWifi80211.h'))
    parts = ['#define SCAN_LEAVE_HEARD 1\n' if 'scanHeardUntilNow(gLink.scan' in radio else '',
             '#define SCAN_PARTS 1\n' if 'WifiScanPart.h' in radio else '']
    for heads in RADIO:
        if isinstance(heads, str):
            parts.append(function(radio, heads))
            continue
        found = [head for head in heads if head in radio.split('\n')]
        parts += [function(radio, head) for head in found[:1]]
    parts.append(region(radio, *NAMES))
    parts += [function(front, head) for head in FRONT]
    Path(sys.argv[1]).write_text('\n'.join(parts))


if __name__ == '__main__':
    main()
