#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 Leo Zhang.
"""Take the restart, power and wait paths out of PianoWifi.cpp for tests/latewifi_host.cpp.

    latewifi_sources.py OUT_FILE [PianoWifi.cpp]

The host test compiles the driver's own text (the whole source needs the kernel's headers). A part that is not in the source
exactly once fails, so the test never runs on a copy that drifted. With an older source (s97's) the parts it does not have yet are
left out, and the same scenarios show what that source does.
"""
import re
import sys
from pathlib import Path

LITERAL = re.compile(r'"(?:[^"\\]|\\.)*"|\'(?:[^\'\\]|\\.)*\'')
FUNCTIONS = (
    'bool lockAcquire(volatile uint32_t *word, uint32_t *waits, unsigned steps)',
    'void lockRelease(volatile uint32_t *word)',
    'int hwVoteLock(void *, int take)',
    'unsigned wcnPutOwners(bool releaseForSleep = false)',
    'void dropChipOwners(bool releaseForSleep = false)',
    'bool fenceDmaWindow()',
    'bool chipPowerOff(PowerState &power, const Options &opt, bool releaseForSleep = false)',
    'bool chipDown(IOService *owner, PowerState &power, const Options &opt, bool releaseForSleep = false)',
    'bool retryChipDown(IOService *owner, PowerState &power, const Options &opt)',
    '__attribute__((noinline)) bool clientWaitHold(uint64_t now, uint64_t &waitFrom, uint32_t generationSeen)',
    'bool startChannel(uint32_t channel)',
    'void linkTeardown()',
    '__attribute__((noinline)) void stopFirmwareScan(uint32_t id)',
    'bool PianoWifi::restartWait(uint32_t pass, PowerState &power, const Options &opt)',
    'void parkRadio()',
)
# What this driver has since the change these tests came with, and what stands in for it in an older source.
ADDED = (
    ('bool wlfwAnnounced(uint32_t node, uint32_t port)', ''),
    ('__attribute__((noinline)) void clientJoinReturns(uint64_t now)', 'void clientJoinReturns(uint64_t) {}\n'),
    ('void eventSleep(uint32_t seen, uint64_t until)', ''),
    ('void linkSleep(uint32_t seen)', ''),
)
# The interrupt and the ladder's sleep: from the line that begins with the first to the one that begins with the second.
REGIONS = (
    ('pianowifi::Msix gMsix;', '// WLAN_EN low and PERST# asserted: every way the radio goes off'),
    ("// ---- the ladder's thread's sleep ----", '// Level 4: the receiver opened at the controller'),
    ('constexpr uint32_t kTag', 'bool lockAcquire'),
)
# name, the statement it begins with, the line it ends before, its signature, what comes first in it and what last
PIECES = (
    ('  int rc = piano_wcn_pmu_lock(&gWcn.rails, 1);\n', '  reportPower(power);\n',
     'int levelTwo(PowerState &power, const Options &opt)', '', '  return rc;'),
    ('  constexpr uint32_t kHelloWaitMs = 500;\n', '  const bool chipFirst = ',
     'bool helloWait()', '', '  return !died && gRouter.hello_received;'),
    ('      bool died = false;\n      while (gClient.step == kWlfwStepModeOff', '      if (gClient.step == kWlfwStepModeOff) wlfwModeOffGiveUp',
     'bool modeOffWait(const uint64_t began)', '', '  return !died;'),
    ('  uint32_t node = 0, port = 0;\n  uint64_t deadline = nowMs() + ', '  if (helloDone)\n',
     'bool serviceWait()', '  bool died = false;\n', '  return !died && wlfwFind(&node, &port);'),
    ('  int last = gClient.step;\n  unsigned heard = 0;', '  // What the firmware said, and what was sent to it.\n',
     'void exchange(uint32_t node, uint32_t port, uint64_t deadline, const uint64_t started)', '',
     '  (void)node; (void)port; (void)started;'),
    ('  const bool calEnded = wlfwCalEnded(gClient);\n', '  if (calEnded) {\n',
     'bool calibrationSettled()', '', '  return calRestart;'),
)


def function(source, head):
    lines = source.split('\n')
    starts = [i for i, line in enumerate(lines) if line == head]
    if len(starts) != 1:
        raise SystemExit(f'latewifi_sources: "{head}" is on {len(starts)} lines, expected 1')
    depth = 0
    for last in range(starts[0] + 1, len(lines)):
        bare = LITERAL.sub('""', lines[last]).split('//')[0]
        depth += bare.count('{') - bare.count('}')
        if depth == 0:
            return '\n'.join(lines[starts[0]:last + 1]) + '\n'
    raise SystemExit(f'latewifi_sources: "{head}" does not close')


def piece(source, begin, end, head, first, tail):
    if source.count(begin) != 1:
        raise SystemExit(f'latewifi_sources: {begin!r} is there {source.count(begin)} times, expected 1')
    at = source.index(begin)
    return f'{head}\n{{\n{first}{source[at:source.index(end, at)]}{tail}\n}}\n'


def region(source, begin, end):
    lines = source.split('\n')
    first, last = ([i for i, line in enumerate(lines) if line.startswith(head)] for head in (begin, end))
    if len(first) != 1 or len(last) != 1 or last[0] < first[0]:
        raise SystemExit(f'latewifi_sources: "{begin}" .. "{end}" are on {len(first)} and {len(last)} lines, expected 1 and 1')
    return '\n'.join(lines[first[0]:last[0]]) + '\n'


def main():
    if len(sys.argv) not in (2, 3):
        raise SystemExit(__doc__)
    path = Path(sys.argv[2]) if len(sys.argv) == 3 else Path(__file__).resolve().parents[1] / 'PianoWifi.cpp'
    source = path.read_text()
    missed = 'uint32_t gClientMissed;' in source
    announced, returns, events, link = (function(source, head) if head in source else instead for head, instead in ADDED)
    parts = ['#define LATEWIFI_MISSED 1\nuint32_t gClientMissed;\n' if missed else '', announced]
    parts += [region(source, *r) for r in REGIONS] + [events, link]
    parts += [function(source, head) for head in FUNCTIONS[:-1]]
    parts.append(returns)
    parts += [piece(source, *p) for p in PIECES]
    parts.append(function(source, FUNCTIONS[-1]))
    Path(sys.argv[1]).write_text('\n'.join(parts))


if __name__ == '__main__':
    main()
