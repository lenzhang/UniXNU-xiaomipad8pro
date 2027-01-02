# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The MiPPS authentication table for the charge pump, read at installation and update from this tablet's OWN HyperOS, and written where
PianoPower reads it: EFI/UniXNU/firmware/PianoPower/mipps-keys.bin, in the driver's own format (ChargeMipps.h: "PMIPKEY1"). A release
carries no such file, and the public kext has no key of its own; with this the charge pump authenticates the owner's Xiaomi charger, the
same as the stock system does, from the owner's own data. Without it (no such HyperOS, another layout) nothing is written and charging
stays as today.

The data lives in the vendor partition's /bin/batterysecret, a small ELF: in its .data stand N seeds of 16 bytes, then N keys of 32, then
a plaintext table of (index, mA) pairs. Other secrets of the same look stand before the seeds, so bytes alone do not tell where the seeds
begin. The code does: it takes the address of each of the three tables, and only one N fits the distances between them. Checked on
OS3.0.303 (N = 10 at VA 0x10078, 0x10118 and 0x10258): the file made from it is, byte for byte, the key file of the private build, whose
keys have authenticated the charger on tablet 1. Another layout gives nothing. Android's partition is mounted read only by stock_firmware.
No byte or hash of the key material is ever printed, logged or returned to anything but the ESP file; the file's own trailing SHA-256 is
what the kext checks.
"""
import hashlib
from pathlib import Path
import struct

from layout import note
import stock_firmware

PATH = 'EFI/UniXNU/firmware/PianoPower/mipps-keys.bin'   # where PianoPower (PIANO_MIPPS_KEY_FILE) reads it
SOURCE = 'bin/batterysecret'                             # in the vendor partition
MAGIC = b'PMIPKEY1'
SEED, KEY = 16, 32              # of one entry, as ChargeMipps.h stores them: seed, then key
ENTRY = SEED + KEY
MAX_ENTRIES = 16                # PIANO_MIPPS_KEYS_MAX


def sections(elf):
    """{name: (address, bytes)} of the program sections of a 64-bit little-endian ELF; {} for anything else."""
    if len(elf) < 64 or elf[:6] != b'\x7fELF\x02\x01':
        return {}
    table, = struct.unpack_from('<Q', elf, 40)
    size, count, names = struct.unpack_from('<HHH', elf, 58)
    if not table or size < 64 or names >= count or table + count * size > len(elf):
        return {}
    rows = [struct.unpack_from('<IIQQQQ', elf, table + i * size) for i in range(count)]
    strings = elf[rows[names][4]:rows[names][4] + rows[names][5]]
    return {strings[name:].split(b'\0', 1)[0].decode('latin1'): (address, elf[offset:offset + length])
            for name, kind, _, address, offset, length in rows if kind == 1 and offset + length <= len(elf)}   # SHT_PROGBITS


def addresses(code, base):
    """The addresses the AArch64 CODE at BASE takes: each adr, and each adrp with the add that follows it."""
    words = struct.unpack(f'<{len(code) // 4}I', code[:len(code) & ~3])
    taken = set()
    for i, word in enumerate(words):
        if word & 0x1f000000 != 0x10000000:
            continue
        value = (word >> 5 & 0x7ffff) << 2 | word >> 29 & 3
        value -= (value >> 20) << 21
        if not word >> 31:
            taken.add(base + 4 * i + value)
        elif i + 1 < len(words) and words[i + 1] & 0xffc00000 == 0x91000000 and words[i + 1] >> 5 & 31 == word & 31:
            taken.add((base + 4 * i & ~0xfff) + (value << 12) + (words[i + 1] >> 10 & 0xfff))
    return taken


def currents(data, at):
    """The plaintext handshake table begins AT: four (command, timeout-ms) pairs (ChargeMipps.h: command number, then timeout ms).
    The command number is one byte; HyperOS OS4 opens the table with command 254, so the ceiling is 255, not 64 (OS3 stays <= 8)."""
    return at + 32 <= len(data) and all(1 <= command <= 255 and 0 < ms <= 6000 and ms % 100 == 0
                                        for command, ms in struct.iter_unpack('<II', data[at:at + 32]))


def locate(elf):
    """[(seed, key)] of the batterysecret ELF; [] when it is not laid out as we know it."""
    found = sections(elf)
    if '.data' not in found or '.text' not in found:
        return []
    base, data = found['.data']
    taken = {address - base for address in addresses(found['.text'][1], found['.text'][0])}
    # the seeds, the keys and the table begin where the code says, and nothing else begins in between
    fits = [(end, n) for end in taken if end >= ENTRY and currents(data, end) for n in range(1, MAX_ENTRIES + 1)
            if {at for at in taken if end - n * ENTRY <= at <= end} == {end - n * ENTRY, end - n * KEY, end}]
    if len(fits) != 1:
        return []
    end, n = fits[0]
    seeds, keys = data[end - n * ENTRY:end - n * KEY], data[end - n * KEY:end]
    entries = [(seeds[i * SEED:(i + 1) * SEED], keys[i * KEY:(i + 1) * KEY]) for i in range(n)]
    # a secret is no run of one byte, and none of them stands there twice
    parts = [part for entry in entries for part in entry]
    return entries if len(set(parts)) == len(parts) and all(len(set(part)) > 4 for part in parts) else []


def pack(entries):
    """The driver's key file: magic, u32 count, u32 48, the entries, SHA-256 of all before it."""
    body = MAGIC + struct.pack('<II', len(entries), ENTRY) + b''.join(seed + key for seed, key in entries)
    return body + hashlib.sha256(body).digest()


def build(shell, target):
    """Write TARGET (the ESP's mipps-keys.bin) from this tablet's own /bin/batterysecret; return TARGET on success, None otherwise. The
    note records only the outcome and the entry count, never a byte or hash of the material. Nothing of an installation depends on it: no
    file means the charge pump runs without authentication, as today."""
    try:
        with stock_firmware.stock(shell) as reader:
            elf = (reader.root('vendor_a') / SOURCE).read_bytes()
        entries = locate(elf)
        if not entries:
            note('mipps-keys', taken='none', why='batterysecret is not laid out as we know it')
            return None
        target.parent.mkdir(parents=True, exist_ok=True)
        part = target.with_name(target.name + '.part')
        part.write_bytes(pack(entries))
        part.chmod(0o600)
        part.replace(target)
    except Exception as error:   # a partition that is not there, a later layout, any reader fault: charging as today
        note('mipps-keys', taken='none', why=f'{type(error).__name__}: {error}'[:160])
        return None
    note('mipps-keys', taken=f'{len(entries)} keys')
    return target
