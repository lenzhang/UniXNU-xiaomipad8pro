#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""exact-args for a RAM image from an installed ESP payload: the RAM head (validation_disables first, reset deadline,
reset to bootloader) + the ESP's macos-27.3 loader line (without validation_disables and piano-boot-args=macos) + the ADT's
/chosen/piano-boot-args-macos tail. Usage: derive-exact.py UNIXNU_TOML KERNEL_MACHO_ADT RESET_SECONDS"""
import re, sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[3] / 'tooling/adt'))
import boot_args as ba
toml, adt, reset = sys.argv[1:4]
text = Path(toml).read_text()
entry = text.split('id = "macos-27.3"\n', 1)[1].split('[[entry]]', 1)[0]
loader = re.search(r'^args = "(.*)"$', entry, re.M).group(1).split()
root = ba.load(Path(adt).read_bytes())
tail = next(p[2] for p in ba.chosen(root)[0] if p[0] == 'piano-boot-args-macos').rstrip(b'\0').decode().split()
head = ['validation_disables=0x800', f'piano-reset-after={reset}', 'piano-reset-to=bootloader']
body = [w for w in loader if w not in ('validation_disables=0x800', 'piano-boot-args=macos')]
assert not any(w.startswith(('piano-reset-after=', 'piano-reset-to=')) for w in body + tail)
print(' '.join(head + body + tail))
