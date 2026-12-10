#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check release feature markers in the section that owns each marker.

Each input JSON maps check names to objects with an "entry" bundle ID and
"section" as [segment, section]. A check can specify "strings" (UTF-8
substrings), "hex" (byte sequences), "symbols" (exact Mach-O names) and
"branches" (direct ARM64 branch targets named by Mach-O symbol).
Pass the linker's --native symbol map for native entries with no symbol
table. Symbol addresses must be inside the named section.
"""
import argparse
import json
from pathlib import Path
import struct

from fileset_kc import Kernelcache


def direct_branches(data, start):
    """Return addresses of direct ARM64 calls and tail calls by destination."""
    sites = {}
    for offset, (word,) in enumerate(struct.iter_unpack('<I', data)):
        if word & 0x7c000000 != 0x14000000:
            continue
        immediate = word & 0x03ffffff
        delta = (immediate ^ 0x02000000) - 0x02000000
        pc = start + offset * 4
        sites.setdefault(pc + delta * 4, []).append(hex(pc))
    return sites


def check_features(kc, checks, native_symbols):
    evidence = {}
    for name, check in checks.items():
        entry = kc.macho(check['entry'])
        segment, section = check['section']
        owner = next((sec for seg in entry['segments'] if seg['name'] == segment
                      for sec in seg['sections'] if sec['name'] == section), None)
        if not owner or not owner['fileoff']:
            raise ValueError(f'{name}: {segment},{section} has no file-backed contents')

        data = kc.section_data(owner)
        start = owner['va']
        end = start + owner['size']
        found = {}
        for key, needles, encode in (
            ('strings', check.get('strings', []), str.encode),
            ('hex', check.get('hex', []), bytes.fromhex),
        ):
            if needles:
                found[key] = {}
            for needle in needles:
                encoded = encode(needle)
                offset = data.find(encoded)
                if not encoded or offset < 0:
                    raise ValueError(f'{name}: {key} marker {needle!r} absent from {segment},{section}')
                found[key][needle] = hex(start + offset)

        if check.get('symbols') or check.get('branches'):
            symbols = dict(native_symbols)
            symbols.update((sym, va) for sym, _, index, _, va in kc.symbols(entry) if index and va)
        if check.get('symbols'):
            found['symbols'] = {}
            for symbol in check['symbols']:
                addr = symbols.get(symbol, 0)
                if not start <= addr < end:
                    raise ValueError(f'{name}: {symbol} absent from {segment},{section}')
                found['symbols'][symbol] = hex(addr)
        if check.get('branches'):
            if section != '__text':
                raise ValueError(f'{name}: branch checks require a __text section')
            calls = direct_branches(data, start)
            found['branches'] = {}
            for symbol in check['branches']:
                sites = calls.get(symbols.get(symbol))
                if not sites:
                    raise ValueError(f'{name}: no direct branch to {symbol} from {segment},{section}')
                found['branches'][symbol] = sites
        if not found:
            raise ValueError(f'{name}: no feature markers specified')
        evidence[name] = {'entry': check['entry'], 'section': check['section'], **found}
    return evidence


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('kc', type=Path)
    parser.add_argument('checks', nargs='+', type=Path, help='one or more JSON feature sets')
    parser.add_argument('--natives', type=Path, help='KC link map of native symbols')
    parser.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()
    try:
        checks = {}
        for path in args.checks:
            more = json.loads(path.read_text())
            duplicate = checks.keys() & more.keys()
            if duplicate:
                raise ValueError(f'{path}: duplicate feature checks: {", ".join(sorted(duplicate))}')
            checks.update(more)
        evidence = check_features(Kernelcache(args.kc.read_bytes()), checks,
                                  json.loads(args.natives.read_text()) if args.natives else {})
    except (KeyError, ValueError) as exc:
        parser.exit(1, f'{args.kc.name}: {exc}\n')
    args.out.write_text(json.dumps(evidence, indent=2, sort_keys=True) + '\n')
    print(f'{args.kc.name}: {len(evidence)} fileset feature checks passed')


if __name__ == '__main__':
    main()
