#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check release feature markers in the section that owns each marker.

Each input JSON maps check names to objects with an "entry" bundle ID and
"section" as [segment, section]. A check can specify "strings" (UTF-8
substrings), "hex" (byte sequences; "??" matches any one byte, so a needle can
skip PC-relative words that move with every link), "symbols" (exact Mach-O
names) and "branches" (direct ARM64 branch targets named by Mach-O symbol), and
"arm64_boot_arg_defaults" (linked integer fallback values at a
PE_parse_boot_argn call site). "vtable_slots" maps a Mach-O vtable symbol to
byte offsets from its address point and the expected target symbol at each offset.
"function" names a symbol in the section: its strings, hex and branches must
then lie between that symbol and the next symbol of the section.
Pass the linker's --native symbol map for native entries with no symbol
table. Symbol addresses must be inside the named section.
"""
import argparse
import json
from pathlib import Path
import re
import struct

from fileset_kc import Kernelcache


def direct_branches(data, start):
    """Return addresses of direct ARM64 calls and tail calls by destination."""
    sites = {}
    for offset, (word,) in enumerate(struct.iter_unpack('<I', data[:len(data) // 4 * 4])):
        if word & 0x7c000000 != 0x14000000:
            continue
        immediate = word & 0x03ffffff
        delta = (immediate ^ 0x02000000) - 0x02000000
        pc = start + offset * 4
        sites.setdefault(pc + delta * 4, []).append(hex(pc))
    return sites


def hex_needle(needle):
    """Compile a hex marker, with "??" for any one byte, to a bytes pattern."""
    tokens = re.findall(r'\?\?|[0-9a-fA-F]{2}', needle)
    if not tokens or ''.join(tokens) != re.sub(r'\s+', '', needle) or all(t == '??' for t in tokens):
        raise ValueError(f'malformed hex marker {needle!r}')
    return re.compile(b''.join(b'.' if t == '??' else re.escape(bytes.fromhex(t)) for t in tokens), re.DOTALL)


def function_range(symbols, function, start, end):
    """Return [function, next symbol) inside one section."""
    address = symbols.get(function, 0)
    if not start <= address < end:
        raise ValueError(f'function {function} is outside the owning section')
    return address, min((va for va in symbols.values() if address < va < end), default=end)


def arm64_signed(value, bits):
    high = 1 << (bits - 1)
    return (value ^ high) - high


def arm64_boot_arg_default(kc, entry, data, start, name, value):
    """Find the u32 fallback selected by an inlined bootArg call."""
    cstring = next(sec for seg in entry['segments'] for sec in seg['sections']
                   if sec['name'] == '__cstring' and sec['fileoff'])
    key = kc.section_data(cstring).find(name.encode() + b'\0')
    if key < 0:
        raise ValueError(f'boot argument {name!r} is absent from the owning cstrings')
    key_address = cstring['va'] + key
    parser = next((addr for sym, _, index, _, addr in kc.symbols(kc.macho('com.apple.kernel'))
                   if index and sym == '_PE_parse_boot_argn'), None)
    code = [word for (word,) in struct.iter_unpack('<I', data)]
    for i in range(len(code) - 8):
        store, adrp, add, stack, size, call, load, compare, select = code[i:i + 9]
        if store & 0xffc003e0 != 0xb90003e0 or call >> 26 != 0b100101:
            continue
        if adrp & 0x9f00001f != 0x90000000 or add & 0xffc003ff != 0x91000000:
            continue
        frame_offset = (store >> 10) & 0xfff
        if (stack, size, compare) != (0x910003e1 | (frame_offset << 12), 0x52800082, 0x7100001f):
            continue
        register, result = store & 31, load & 31
        if load != (0xb94003e0 | (frame_offset << 10) | result):
            continue
        if select != (0x1a800000 | (result << 16) | (register << 5) | (select & 31)):
            continue
        address = start + i * 4
        immediate = ((adrp >> 5) & 0x7ffff) << 2 | ((adrp >> 29) & 3)
        string = ((address + 4) & ~0xfff) + (arm64_signed(immediate, 21) << 12) + ((add >> 10) & 0xfff)
        target = address + 20 + arm64_signed(call & 0x03ffffff, 26) * 4
        if string != key_address or target != parser:
            continue
        # The release compiler keeps this constant in a callee-saved word
        # register and can reuse it for multiple boot arguments (ac1 and hispeed1).
        if not 19 <= register <= 28:
            continue
        for prior in range(i - 1, max(-1, i - 65), -1):
            word = code[prior]
            if word & 0xffe0001f == 0x52800000 | register:
                actual = (word >> 5) & 0xffff
                if actual == value:
                    return {'value': actual, 'call_site': hex(address + 20),
                            'default_load': hex(start + prior * 4), 'key_address': hex(key_address)}
                break
    raise ValueError(f'no linked {name}={value} fallback to PE_parse_boot_argn')


def check_vtable_slots(tables, symbols, targets, start, end):
    evidence = {}
    for table, slots in tables.items():
        address = symbols.get(table, 0)
        if not start <= address < end:
            raise ValueError(f'{table} is outside the owning section')
        evidence[table] = {}
        for offset, symbol in slots.items():
            displacement = int(offset, 0)
            site = address + 16 + displacement  # Skip offset-to-top and RTTI.
            if displacement < 0 or displacement % 8 or site + 8 > end:
                raise ValueError(f'{table}+{offset} is outside the owning section or unaligned')
            target = targets.get(site)
            if target is None or target != symbols.get(symbol):
                raise ValueError(f'{table}+{offset} does not resolve to {symbol}')
            evidence[table][offset] = {'site': hex(site), 'target': hex(target), 'symbol': symbol}
    return evidence


def check_features(kc, checks, native_symbols):
    evidence = {}
    targets = None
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
        if check.get('symbols') or check.get('branches') or check.get('vtable_slots') or check.get('function'):
            symbols = dict(native_symbols)
            symbols.update((sym, va) for sym, _, index, _, va in kc.symbols(entry) if index and va)
        # The search window for strings, hex and branches: the whole section, or one function of it.
        scope, scope_start, scope_end = data, start, end
        if check.get('function'):
            if section != '__text':
                raise ValueError(f'{name}: function scopes require a __text section')
            scope_start, scope_end = function_range(symbols, check['function'], start, end)
            scope = data[scope_start - start:scope_end - start]
            found['function'] = {check['function']: [hex(scope_start), hex(scope_end)]}
        where = f'{segment},{section}' + (f' {check["function"]}' if check.get('function') else '')
        for key, needles, compile_ in (
            ('strings', check.get('strings', []), lambda n: re.compile(re.escape(n.encode()))),
            ('hex', check.get('hex', []), hex_needle),
        ):
            if needles:
                found[key] = {}
            for needle in needles:
                if not needle:
                    raise ValueError(f'{name}: empty {key} marker')
                match = compile_(needle).search(scope)
                if not match:
                    raise ValueError(f'{name}: {key} marker {needle!r} absent from {where}')
                found[key][needle] = hex(scope_start + match.start())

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
            calls = direct_branches(scope, scope_start)
            found['branches'] = {}
            for symbol in check['branches']:
                sites = calls.get(symbols.get(symbol))
                if not sites:
                    raise ValueError(f'{name}: no direct branch to {symbol} from {where}')
                found['branches'][symbol] = sites
        if check.get('arm64_boot_arg_defaults'):
            if section != '__text':
                raise ValueError(f'{name}: boot argument checks require a __text section')
            found['arm64_boot_arg_defaults'] = {
                arg: arm64_boot_arg_default(kc, entry, data, start, arg, value)
                for arg, value in check['arm64_boot_arg_defaults'].items()
            }
        if check.get('vtable_slots'):
            if targets is None:
                targets = {site: target for site, _, target, *_ in kc.chained_sites()}
                kernel_symbols = {sym: va for sym, _, index, _, va in kc.symbols(kc.macho('com.apple.kernel'))
                                  if index and va}
            found['vtable_slots'] = check_vtable_slots(check['vtable_slots'], kernel_symbols | symbols,
                                                      targets, start, end)
        if not found.keys() - {'function'}:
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
