#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The slot count of a native kext class's vtable, read from its relocatable object (a host-side check of the KC link's).

    check-kext-vtable-slots.py OBJECT.o CLASS=SLOTS [CLASS=SLOTS ...]

A class's `__ZTV<len><name>` is followed in __DATA,__const by the next vtable's two header words, and the object emits one more
padding word, so the slots are (next symbol - vtable symbol) / 8 - 3. tooling/kc/kc-build.py (check_vtable, the "vtable" and
"extra_vtables" entries of tooling/k27/kext/*.json) compares each slot with the base class's vtable in the collection; this
catches the layout mistake before it, with no collection: a subclass of IOEthernetInterface built against a header whose reserved
slots differ from 27.3's (tooling/k27/sync-ionetworkinterface-188.py) has another count than the family's 346, and
IOEthernetController's is 400. Exit 1 when a count differs or a class is not found.
"""
import re
import subprocess
import sys


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    obj, wanted = sys.argv[1], dict(a.split('=') for a in sys.argv[2:])
    out = subprocess.run(['nm', '-n', '-m', obj], capture_output=True, text=True, check=True).stdout
    syms = []
    for line in out.splitlines():
        m = re.match(r'([0-9a-f]+) \((\w+),(\w+)\) \w+(?: \w+)? (\S+)$', line)
        if m:
            syms.append((int(m.group(1), 16), m.group(2) + ',' + m.group(3), m.group(4)))
    failed = False
    for name, expected in wanted.items():
        symbol = f'__ZTV{len(name)}{name}'
        at = next((i for i, s in enumerate(syms) if s[2] == symbol), None)
        if at is None:
            print(f'check-kext-vtable-slots: {symbol} not in {obj}', file=sys.stderr)
            failed = True
            continue
        nxt = next((s for s in syms[at + 1:] if s[0] > syms[at][0] and s[1] == syms[at][1]), None)
        if nxt is None:
            print(f'check-kext-vtable-slots: no symbol after {symbol}', file=sys.stderr)
            failed = True
            continue
        slots = (nxt[0] - syms[at][0]) // 8 - 3
        print(f'check-kext-vtable-slots: {name}: {slots} slots (expected {expected})', file=sys.stderr)
        failed |= slots != int(expected)
    sys.exit(1 if failed else 0)


if __name__ == '__main__':
    main()
