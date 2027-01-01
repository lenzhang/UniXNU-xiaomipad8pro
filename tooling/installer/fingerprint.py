# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""What the fingerprint sensor needs, read at each installation and update from this tablet's OWN HyperOS and put on the ESP, from where
macOS takes it at the next start (tooling/native/piano-touchid/piano-touchid.sh). A release carries none of it.

  modem  image/gfpia.mdt and its parts     the sensor maker's application for the secure world, signed for this tablet's kind: one file
  odm    lib64/libgf_hal.so                two tables of numbers that application is given: models of the sensor and of a palm

Both partitions are mounted read-only. Without the files there is no Touch ID and nothing else is different."""
import hashlib
import importlib.machinery
import importlib.util
from pathlib import Path
import struct

from layout import note
import stock_firmware

FOLDER = 'EFI/UniXNU/firmware/PianoFingerprint'
SUMS = 'SHA256SUMS'
APPLICATION = 'gfpia.elf'
MODELS = {'piano-goodix-cap-s.bin': ('__asp_CAP_S_2_bin', 0x4b540),
          'piano-goodix-dubai-u4.bin': ('DLWeightLightDubaiU4_12_10_14MisTouch', 0x48c88)}
LIBRARY = 'lib64/libgf_hal.so'
MAX_LIBRARY = 64 << 20


def symbol(image, name, size):
    """SIZE bytes of the dynamic symbol NAME of a 64-bit ELF library."""
    headers, = struct.unpack_from('<Q', image, 32)
    count, = struct.unpack_from('<H', image, 56)
    segments = [struct.unpack_from('<II6Q', image, headers + 56 * i) for i in range(count)]

    def at(address, length):
        for kind, _, offset, start, _, in_file, _, _ in segments:
            if kind == 1 and start <= address and address + length <= start + in_file and offset + in_file <= len(image):
                return image[offset + address - start:offset + address - start + length]
        raise ValueError(f'{name}: not in the file')
    tables = {}
    for kind, _, offset, _, _, in_file, _, _ in segments:
        if kind == 2:
            tables = dict(struct.iter_unpack('<QQ', image[offset:offset + in_file // 16 * 16]))
    strings, symbols, wanted = tables[5], tables[6], name.encode() + b'\0'   # DT_STRTAB, DT_SYMTAB; the string table comes after
    for entry in range(symbols, strings, 24):
        label, _, _, section, address, length = struct.unpack('<IBBHQQ', at(entry, 24))
        if section and label <= tables[10] - len(wanted) and at(strings + label, len(wanted)) == wanted:   # DT_STRSZ
            if length != size:
                raise ValueError(f'{name} has {length} bytes, not {size}')
            return at(address, size)
    raise ValueError(f'no {name}')


def _squash():
    path = str(Path(__file__).resolve().parent / 'stage-firmware')
    spec = importlib.util.spec_from_loader('stage_firmware', importlib.machinery.SourceFileLoader('stage_firmware', path))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.squash_mdt


def build(shell, target):
    """{name: path} of the files in the folder TARGET, SHA256SUMS last; {} with a line in the log where HyperOS has no such files or files of
    another form: nothing of an installation depends on them, and what an earlier one put on the ESP stays."""
    step = 'application'
    try:
        with stock_firmware.stock(shell) as reader:
            files = {APPLICATION: _squash()(reader.root('modem_a') / 'image', 'gfpia')}
            step = 'models'
            library = reader.root('odm_a') / LIBRARY
            if library.stat().st_size > MAX_LIBRARY:
                raise ValueError('size')
            image = library.read_bytes()
            files.update({name: symbol(image, *where) for name, where in MODELS.items()})
        step = 'file'
        files[SUMS] = ''.join(f'{hashlib.sha256(data).hexdigest()}  {name}\n' for name, data in files.items()).encode()
        target.mkdir(parents=True, exist_ok=True)
        for name, data in files.items():
            (target / name).write_bytes(data)
    except Exception as error:   # whatever a later Android's files do to the readers: an installation never stops here
        note('fingerprint', taken='none', step=step, error=type(error).__name__)
        return {}
    note('fingerprint', taken='all')
    return {name: target / name for name in files}
