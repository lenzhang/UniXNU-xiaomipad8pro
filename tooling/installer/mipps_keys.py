# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The MiPPS authentication table for the charge pump, read at installation and update from this tablet's OWN HyperOS, and written where
PianoPower reads it: EFI/UniXNU/firmware/PianoPower/mipps-keys.bin, in the driver's own format (ChargeMipps.h: "PMIPKEY1"). A release
carries no such file, and the public kext has no key of its own; with this the charge pump authenticates the owner's Xiaomi charger, the
same as the stock system does, from the owner's own data. Without it (no such HyperOS, another layout) nothing is written and charging
stays as today.

The data lives in the vendor partition's /bin/batterysecret, a small ELF whose .data section is an array of {seed[16], key[32]} entries
followed by a plaintext current/voltage gear table (the Ubuntu port's kernel comment names the table at VA 0x10258, which is where that
gear table begins: confirmed structurally against OS3.0.303's stock dump, W-525). The table is found by its shape, not a fixed offset:
the leading all-0x00/0xFF header, then N entries of 48 bytes, then the gear table. Android's partition is mounted read only by
stock_firmware. No byte or hash of the key material is ever printed, logged or returned to anything but the ESP file; the file's own
trailing SHA-256 is what the kext checks.
"""
import hashlib
from pathlib import Path
import struct

from board import REPO  # noqa: F401  (kept for parity with the other device-file builders; REPO unused directly)
from layout import note
import stock_firmware

PATH = 'EFI/UniXNU/firmware/PianoPower/mipps-keys.bin'   # where PianoPower (PIANO_MIPPS_KEY_FILE) reads it
SOURCE = 'bin/batterysecret'                             # in the vendor partition
MAGIC = b'PMIPKEY1'
ENTRY = 48                      # seed[16] + key[32], as ChargeMipps.h stores it
MAX_ENTRIES = 16               # PIANO_MIPPS_KEYS_MAX
MIN_ENTRIES = 1


def _data_section(elf):
    """The file bytes of the ELF's .data section (its name, else the writable non-SHT_NOBITS PT_LOAD), or None. 64-bit little-endian
    only, which this tablet's userspace is."""
    if len(elf) < 64 or elf[:4] != b'\x7fELF' or elf[4] != 2 or elf[5] != 1:
        return None
    e_shoff, = struct.unpack_from('<Q', elf, 40)
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from('<HHH', elf, 58)
    if not e_shoff or e_shnum == 0 or e_shstrndx >= e_shnum:
        return None
    end = e_shoff + e_shnum * e_shentsize
    if e_shentsize < 64 or end > len(elf):
        return None
    sh = [struct.unpack_from('<IIQQQQIIQQ', elf, e_shoff + i * e_shentsize) for i in range(e_shnum)]
    str_off, str_size = sh[e_shstrndx][4], sh[e_shstrndx][5]
    if str_off + str_size > len(elf):
        return None

    def name(off):
        if off >= str_size:
            return ''
        nul = elf.find(b'\x00', str_off + off, str_off + str_size)
        return elf[str_off + off:nul].decode('latin1') if nul >= 0 else ''

    SHT_PROGBITS, SHF_WRITE, SHF_ALLOC = 1, 0x1, 0x2
    for sh_name, sh_type, sh_flags, _addr, sh_off, sh_size, *_ in sh:
        if name(sh_name) == '.data' and sh_type == SHT_PROGBITS and sh_off + sh_size <= len(elf):
            return bytes(elf[sh_off:sh_off + sh_size])
    for sh_name, sh_type, sh_flags, _addr, sh_off, sh_size, *_ in sh:
        if sh_type == SHT_PROGBITS and (sh_flags & SHF_WRITE) and (sh_flags & SHF_ALLOC) and sh_off + sh_size <= len(elf):
            return bytes(elf[sh_off:sh_off + sh_size])
    return None


def _gear_table_start(seg, frm):
    """The offset (>= frm, a multiple of 4) where the plaintext gear table begins: four or more consecutive (index, current_ma) u32
    pairs with a small ascending-or-equal index in 1..64 and a current that is a non-zero multiple of 100 up to 6000. None if absent."""
    frm = (frm + 3) & ~3
    for off in range(frm, len(seg) - 32, 4):
        ok = True
        for k in range(4):
            idx, cur = struct.unpack_from('<II', seg, off + 8 * k)
            if not (1 <= idx <= 64 and cur and cur % 100 == 0 and cur <= 6000):
                ok = False
                break
        if ok:
            return off
    return None


def _nontrivial(block):
    """An entry's seed or key that is not all zero and not all 0xFF (a real secret is neither)."""
    return any(b != 0 for b in block) and any(b != 0xFF for b in block)


def locate(seg):
    """(offset, count) of the {seed,key} table inside .data bytes SEG, by its shape; None when the shape is not the one we know. No byte
    of the table is returned or logged here."""
    if not seg:
        return None
    header = 0
    while header < len(seg) and seg[header] in (0x00, 0xFF):
        header += 1
    gear = _gear_table_start(seg, header)
    if gear is None or gear <= header:
        return None
    span = gear - header
    if span % ENTRY or not (MIN_ENTRIES <= span // ENTRY <= MAX_ENTRIES):
        return None
    count = span // ENTRY
    for i in range(count):
        entry = seg[header + i * ENTRY:header + (i + 1) * ENTRY]
        if not _nontrivial(entry[:16]) or not _nontrivial(entry[16:]):
            return None
    return header, count


def pack(table):
    """The driver's key file from the raw TABLE bytes (count * 48): magic, u32 count, u32 48, the entries, SHA-256 of all before it."""
    count = len(table) // ENTRY
    head = MAGIC + struct.pack('<II', count, ENTRY)
    body = head + table
    return body + hashlib.sha256(body).digest()


def from_batterysecret(elf):
    """The packed key file from the batterysecret ELF bytes, or None with no detail (never any key byte). For the unit test and build()."""
    seg = _data_section(elf)
    found = locate(seg) if seg else None
    if not found:
        return None
    off, count = found
    table = seg[off:off + count * ENTRY]
    if len(table) != count * ENTRY:
        return None
    return pack(table), count


def build(shell, target):
    """Write TARGET (the ESP's mipps-keys.bin) from this tablet's own /bin/batterysecret; return TARGET on success, None otherwise. The
    note records only the outcome and the entry count, never a byte or hash of the material. Nothing of an installation depends on it: no
    file means the charge pump runs without authentication, as today."""
    try:
        with stock_firmware.stock(shell) as reader:
            elf = (reader.root('vendor_a') / SOURCE).read_bytes()
        if not elf:
            note('mipps-keys', taken='none', why='no batterysecret in vendor')
            return None
        made = from_batterysecret(elf)
        if not made:
            note('mipps-keys', taken='none', why='batterysecret has no key table of the shape we know')
            return None
        data, count = made
        target.parent.mkdir(parents=True, exist_ok=True)
        part = target.with_name(target.name + '.part')
        part.write_bytes(data)
        part.chmod(0o600)
        part.replace(target)
    except Exception as error:   # a partition that is not there, a later layout, any reader fault: charging as today
        note('mipps-keys', taken='none', why=f'{type(error).__name__}: {error}'[:160])
        return None
    note('mipps-keys', taken=f'{count} keys')
    return target
