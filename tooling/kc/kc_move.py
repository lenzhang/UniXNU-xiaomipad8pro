# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# Origin: yzddmr6/onepluspad-2pro-macos 219fb8a00085abcf02b72681a257bc5d669542b9 tools/build-support/collection.py
"""Move the code of kept kexts out of the kernel's segments, in the base collection itself.

kc-build.py keeps each kept kext at the base's addresses and copies the kernel over Apple's, where ours is larger: its
__TEXT_EXEC reaches down into the code of the kexts before Apple's. kc_layout.py gives those kexts another place in the
code this collection drops and calls move() here."""

import struct

CODE = '__TEXT_EXEC'
# A moved code segment keeps its offset in the collection's 16 KiB page, so the low 12 bits that
# ADD and LDR add to an ADRP page stay valid.
PAGE = 0x4000
KERNEL = 'com.apple.kernel'
LC_FUNCTION_STARTS = 0x26


def _signed(value, bits):
    return value - (1 << bits) if value >> (bits - 1) else value


def pc_relative(word, pc):
    """(target, is_page) of an A64 instruction's PC-relative operand; an ADRP's target is its 4 KiB page."""
    if word & 0x7c000000 == 0x14000000:                                       # B, BL
        return pc + 4 * _signed(word & 0x3ffffff, 26), False
    if word & 0xff000000 == 0x54000000 or word & 0x7e000000 == 0x34000000 or word & 0x3b000000 == 0x18000000:
        return pc + 4 * _signed(word >> 5 & 0x7ffff, 19), False               # B.cond, CBZ/CBNZ, LDR (literal)
    if word & 0x7e000000 == 0x36000000:                                       # TBZ, TBNZ
        return pc + 4 * _signed(word >> 5 & 0x3fff, 14), False
    if word & 0x1f000000 == 0x10000000:                                       # ADR, ADRP
        offset = _signed((word >> 5 & 0x7ffff) << 2 | word >> 29 & 3, 21)
        return ((pc & ~0xfff) + (offset << 12), True) if word >> 31 else (pc + offset, False)
    return None


def move_code(words, old, new, own):
    """The instruction WORDS of a kext's code at OLD, rewritten for NEW (a whole number of 4 KiB pages away).

    A kext of the collection reaches everything outside its own segments through chained pointers (its stubs
    load its GOT) and its other segments OWN ((start, end) pairs) through ADRP: those ADRPs follow the move.
    Any other operand that leaves the code means the kext cannot be moved this way."""
    end = old + 4 * len(words)
    out = list(words)
    for index, word in enumerate(words):
        pc = old + 4 * index
        found = pc_relative(word, pc)
        if found is None:
            continue
        target, page = found
        if (old & ~0xfff if page else old) <= target < end:
            continue
        if not page or not any(start & ~0xfff <= target < stop for start, stop in own):
            raise ValueError(f'the instruction at {pc:#x} reaches {target:#x}, outside its kext')
        offset = (target - ((new + 4 * index) & ~0xfff)) >> 12
        out[index] = word & 0x9f00001f | (offset & 3) << 29 | (offset >> 2 & 0x7ffff) << 5
    return out


def choose_places(moves, region, taken):
    """New starts for MOVES ({name: (start, size)}) inside REGION ((start, end)) and outside TAKEN ((start, end)
    pairs), largest first, each in the smallest gap that holds it at its offset in the page (as kc-build places
    the native kexts)."""
    taken = sorted(taken)
    places = {}
    for name, (start, size) in sorted(moves.items(), key=lambda item: (-item[1][1], item[0])):
        best, cursor = None, region[0]
        for low, high in taken + [(region[1], region[1])]:
            at, end = cursor + (start - cursor) % PAGE, min(low, region[1])
            if at + size <= end and (best is None or end - at < best[0]):
                best = (end - at, at)
            cursor = max(cursor, high)
        if best is None:
            raise ValueError(f'{name}: no gap of {size:#x} bytes for its code')
        places[name] = best[1]
        taken = sorted(taken + [(best[1], best[1] + size)])
    return places


def shift_function_starts(blob, delta):
    """LC_FUNCTION_STARTS data (ULEB128 offsets, the first from the __TEXT segment) with every function DELTA
    bytes away: a kext's functions all lie in its one code segment."""
    values, value, shift = [], 0, 0
    for byte in blob:
        value |= (byte & 0x7f) << shift
        shift += 7
        if not byte & 0x80:
            if not value:
                break
            values.append(value)
            value = shift = 0
    values[0] += delta
    out = bytearray()
    for value in values:
        while value >> 7:
            out.append(value & 0x7f | 0x80)
            value >>= 7
        out.append(value)
    if len(out) >= len(blob):
        raise ValueError('function starts outgrow their space')
    return bytes(out) + bytes(len(blob) - len(out))


def move(kc, libraries, kept, held, places):
    """The bytes of the collection KC with the code of the kexts in PLACES ({name: new offset}) at its new place.

    LIBRARIES maps each kext to its OSBundleLibraries. KEPT names the kexts kc-build.py keeps, HELD also the kernel and
    the kexts a stand-in replaces. The code is rewritten by move_code, and the chained pointers' targets, the load
    command, the symbols and the function starts follow."""
    data = bytearray(kc.data)
    segments = {name: [s for s in kc.macho(name)['segments'] if s['size'] and s['name'] != '__LINKEDIT']
                for name in kc.entries}
    moves = {name: next(s for s in segments[name] if s['name'] == CODE) for name in places}
    places = {name: kc.base + place for name, place in places.items()}

    def words(segment):
        return struct.unpack_from(f'<{segment["size"] // 4}I', kc.data, segment['va'] - kc.base)

    def own(name, code):
        return [(s['va'], s['va'] + s['size']) for s in segments[name] if s is not code]

    moved = {}
    for name, code in moves.items():
        try:
            moved[name] = move_code(words(code), code['va'], places[name], own(name, code))
            # Only the kexts that list it as a library can reference it; they must do so through chained pointers.
            for user in sorted(n for n in kept if name in libraries[n]):
                user_code = next(s for s in segments[user] if s['name'] == CODE)
                move_code(words(user_code), user_code['va'], user_code['va'], own(user, user_code))
        except ValueError as error:
            raise ValueError(f'{name} cannot move: {error}') from None
    # Dropped kexts give up the code they had where the moved code goes, so that kc-build does not clear it.
    for other in sorted(set(kc.entries) - held):
        for s in segments[other]:
            if s['name'] == CODE and any(new < s['va'] + s['size'] and s['va'] < new + moves[name]['size']
                                         for name, new in places.items()):
                data[s['va'] - kc.base:s['va'] - kc.base + s['size']] = bytes(s['size'])
                struct.pack_into('<Q', data, s['command_offset'] + 32, 0)
                struct.pack_into('<Q', data, s['command_offset'] + 48, 0)
    for code in moves.values():
        data[code['va'] - kc.base:code['va'] - kc.base + code['size']] = bytes(code['size'])
    sites = list(kc.chained_sites())
    for name, code in sorted(moves.items()):
        old, size, new = code['va'], code['size'], places[name]
        struct.pack_into(f'<{size // 4}I', data, new - kc.base, *moved[name])
        for site, value, target, *_ in sites:
            if old <= site < old + size:
                raise ValueError(f'{name}: chained pointer at {site:#x} in its code')
            if old <= target < old + size:
                struct.pack_into('<Q', data, site - kc.base, value & ~0x3fffffff | target - old + new - kc.base)
        struct.pack_into('<QQQ', data, code['command_offset'] + 24, new, size, new - kc.base)
        for sect in code['sections']:
            struct.pack_into('<QQI', data, sect['command_offset'] + 32, sect['va'] - old + new, sect['size'],
                             sect['va'] - old + new - kc.base)
        symoff, count, _, _ = kc.macho(name)['symtab']
        for entry in range(symoff, symoff + 16 * count, 16):
            kind, value = data[entry + 4], struct.unpack_from('<Q', data, entry + 8)[0]
            if kind & 0x0e == 0x0e and not kind & 0xe0 and old <= value < old + size:
                struct.pack_into('<Q', data, entry + 8, value - old + new)
        at = kc.entries[name]['fileoff']
        command = at + 32
        for _ in range(struct.unpack_from('<I', data, at + 16)[0]):
            kind, length = struct.unpack_from('<II', data, command)
            if kind == LC_FUNCTION_STARTS:
                offset, length_ = struct.unpack_from('<II', data, command + 8)
                data[offset:offset + length_] = shift_function_starts(bytes(data[offset:offset + length_]), new - old)
            command += length
        print(f'{name}: code {old:#x}-{old + size:#x} moved to {new:#x}, out of the kernel\'s')
    return data
