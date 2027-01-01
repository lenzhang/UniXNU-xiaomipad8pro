# SPDX-License-Identifier: GPL-2.0-or-later
"""The speakers' tuning and calibration for macOS's audio driver, read at each installation and update from this tablet's OWN HyperOS, and
written where PianoAudio reads them: EFI/UniXNU/firmware/PianoAudio/spk-own.bin (package/PianoAudio/AudioSpkOwn.h). A release carries none
of them: without them the speakers play without the stock speaker protection, and so 4.5 dB below the stock level.

  odm      etc/acdbdata/Mi/Mi_acdb_cal.acdb   the stock protection's parameters (tooling/audio/spk-prot-extract.py), the same on tablets
                                              with the same HyperOS
  persist  audio/fsalgo_rdc.bin               the resistance of this tablet's own four voice coils, measured in the factory
  odm      etc/dolby/dax-default.xml          Xiaomi's Dolby tuning (tooling/audio/spk-dolby-extract.py), only in a build that has the
                                              table of the Dolby parameters (DOLBY_MAP), which this repository does not publish

Both partitions are mounted read-only and nothing is ever written to them. No value, size or digest of the data is printed or logged, and
no text of the readers' errors, which can quote the data: only which step did not work."""
import hashlib
import importlib.util
import struct

from board import REPO
from layout import note
import stock_firmware

PATH = 'EFI/UniXNU/firmware/PianoAudio/spk-own.bin'
ACDB = 'etc/acdbdata/Mi/Mi_acdb_cal.acdb'
COILS = 'audio/fsalgo_rdc.bin'
DOLBY = 'etc/dolby/dax-default.xml'
DOLBY_MAP = REPO / 'tooling/audio/dolby-map.txt'   # never committed (spk-dolby-extract.py)
PROFILE = 'Movie'                                  # what HyperOS plays films with, and our own tablets since 2026-11-27
MAGIC, MOST = b'PSPKOWN1', 256 << 10
MAX_ACDB = 64 << 20


def _tool(name):
    spec = importlib.util.spec_from_file_location(name.replace('-', '_'), REPO / 'tooling/audio' / (name + '.py'))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def mark(serial):
    """Whose file it is: the driver compares this with the serial number its bootloader gave (/chosen piano-hw-serial)."""
    return hashlib.sha256(b'piano-speaker-1:' + serial.lower().encode()).digest()[:16]


def pack(params, coils, dolby, serial):
    body = MAGIC + struct.pack('<4I', len(params), len(coils), len(dolby), 0) + mark(serial) + params + coils + dolby
    data = body + hashlib.sha256(body).digest()
    if len(data) > MOST:
        raise ValueError('larger than the driver takes')
    return data


def _read(path, most):
    with path.open('rb') as stream:
        data = stream.read(most + 1)
    if not 0 < len(data) <= most:
        raise ValueError('size')
    return data


def build(shell, target, serial):
    """TARGET, the driver's file; None, with a line in the log, where HyperOS has no such data or data of another form: nothing of an
    installation depends on it, sound then works as it did, and what an earlier installation put on the ESP stays."""
    step, dolby, without = 'tablet', b'', 'table'
    try:
        if not serial:
            raise ValueError('no serial number')
        with stock_firmware.stock(shell) as reader:
            step = 'tuning'
            protection, acdb = _tool('spk-prot-extract'), _read(reader.root('odm_a') / ACDB, MAX_ACDB)
            params = protection.pack(protection.collect(protection.Acdb(acdb)))
            step = 'calibration'
            shell.run('blockdev --setro /dev/disk/by-partlabel/persist')
            coils = _read(reader.root('persist') / COILS, 16)
            protection.check_re25(coils)
            if DOLBY_MAP.is_file():
                try:
                    extract = _tool('spk-dolby-extract')
                    xml = _read(reader.root('odm_a') / DOLBY, 4 << 20)
                    entries, pregain, *_ = extract.build(acdb, xml, DOLBY_MAP.read_text(), PROFILE)
                    dolby, without = extract.pack(entries, pregain), ''
                except Exception as error:   # the protection goes without it
                    without = type(error).__name__
        step = 'file'
        data = pack(params, coils, dolby, serial)
        target.parent.mkdir(parents=True, exist_ok=True)
        target.unlink(missing_ok=True)
        target.touch(0o600)
        target.write_bytes(data)
    except Exception as error:   # whatever a later Android's files do to the readers: an installation never stops here
        note('speaker-tuning', taken='none', step=step, error=type(error).__name__)
        return None
    note('speaker-tuning', taken='protection+dolby' if dolby else 'protection', **({} if dolby else dict(no_dolby=without)))
    return target
