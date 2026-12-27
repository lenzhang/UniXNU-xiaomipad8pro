# SPDX-License-Identifier: GPL-2.0-or-later
"""The build image of Dockerfile, which build-linux and tooling/linux-build run their compilers in."""
import hashlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
PARTS = ('Dockerfile', 'apple-tool', 'xnu-linux.mk', 'cc_kext.c',
         *sorted(path.relative_to(HERE).as_posix() for path in (HERE / 'include').rglob('*.h')))


def image():
    """The image's name says what it was built from: another recipe or tool is another image."""
    total = hashlib.sha256()
    for name in PARTS:
        total.update((HERE / name).read_bytes())
    return f'piano-build:{total.hexdigest()[:16]}'
