#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Make a package step's kit seal script describe the loader boot_a, not the selector the unit ran before.

  patch-seal.py KIT/logs/seal-s36pNN-padX.py

The seal scripts of the Step 65-77 line write manifest changes.boot_a with the note 'installed selector-v2 padN-1213 (the
forward and rollback boot_a), same bytes as S36pNN'. With the loader that note is false: the manifest's boot_a data
(selector_v2.signed, rollback_boot) already name the loader from the pins, so only the note is replaced, by an expression that
names the loader step and the boot_a the unit ran before. Idempotent; exactly one note per script, else refused.
"""
import os
import re
import sys
from pathlib import Path

OLD = re.compile(r"'note': 'installed selector-v2 pad\d-1213 \(the forward and rollback boot_a\), same bytes as S36p\d+'")
NEW = ("'note': 'the loader boot_a (the forward and rollback boot_a, Step 3.6.BOOT_LOGO_STEP on); before it the unit ran ' "
       "+ str((pad.get('selector_v2') or {}).get('previous', {}).get('image')) + ' (the deeper rollback)'")


def patch(text):
    if NEW in text:
        return text
    found = OLD.findall(text)
    if len(found) != 1:
        raise SystemExit(f'{len(found)} boot_a notes of the 1213 selector in the seal script (exactly one expected)')
    return OLD.sub(lambda match: NEW, text)


def main():
    path = Path(sys.argv[1]) if len(sys.argv) == 2 else sys.exit(__doc__)
    text = patch(path.read_text())
    temp = path.with_name(path.name + '.new')
    temp.write_text(text)
    os.chmod(temp, path.stat().st_mode & 0o777)
    os.replace(temp, path)
    print(f'{path}: the boot_a note names the loader')


if __name__ == '__main__':
    main()
