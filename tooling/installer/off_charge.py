# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Whether a tablet switched off from macOS may charge in HyperOS's own charging mode (W-516, docs/drivers/off-charging.md): only with a
whole HyperOS in slot A, which is the one its kernel in boot_a goes with. Anything else would end in fastboot when a charger comes."""
import struct
import zlib

from layout import note
import slots

PATH = 'EFI/UniXNU/off-charge'   # where tooling/update/piano-update.sh reads it at each start of macOS


def checksum(path):
    """Of the first block of slot B's table in super, as package/NativeUfs/OffCharge.h takes it at each start: an update of HyperOS from
    slot A writes that table before anything of slot A goes. 0: no."""
    if slots.whole(path, 'a') is not True or not slots.goes_with(path('vendor_boot_a'), slots.wanted(path)):
        return 0
    with path('super').open('rb') as disk:
        disk.seek(slots.PAGE)
        magic, size, count = struct.unpack('<I36xII', disk.read(48))
        if magic != slots.GEOMETRY_MAGICS[0] or count < 2 or not size or size % slots.PAGE:
            return 0
        disk.seek(3 * slots.PAGE + size)
        block = disk.read(slots.PAGE)
    return (zlib.crc32(block) & 0x7fffffff or 1) if len(block) == slots.PAGE else 0


def build(shell, target):
    """TARGET, the number for the driver. Always written, so that an earlier installation's never stays: 0 where it is not certain."""
    value, why = 0, ''
    try:
        value = checksum(lambda name: shell.path('/dev/disk/by-partlabel/' + name))
    except Exception as error:   # whatever a later Android's metadata does to the readers: an installation never stops here
        why = f'{type(error).__name__}: {error}'[:200]
    note('off-charge', charging='HyperOS' if value else 'none', **({'error': why} if why else {}))
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text(f'{value}\n')
    return target
