# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
# Origin: yzddmr6/onepluspad-2pro-macos image/disabled-jobs, image/seed_settings.py
# at 8ba1bacd308cd8c9f370867ffa0f331450a854c4. See UPSTREAM.
"""Return the factory Data copy to launchd defaults before its first scan."""
from pathlib import Path
import plistlib

JOBS = Path(__file__).with_name('retired-jobs').read_text().split()


def restore(mount):
    # The input can itself be a staged desktop seed. Only the private copy
    # belongs to the factory. Retained Data goes through launchctl instead.
    path = mount.resolve() / 'private/var/db/com.apple.xpc.launchd/disabled.plist'
    if path.resolve() != path:
        raise SystemExit('battery history: symbolic link in seed overrides path')
    if not path.exists():
        return
    raw = path.read_bytes()
    original = plistlib.loads(raw)
    overrides = original.copy()
    for label in JOBS:
        if overrides.get(label) is True:
            del overrides[label]
    if overrides != original:
        fmt = plistlib.FMT_BINARY if raw.startswith(b'bplist00') else plistlib.FMT_XML
        # Keep the seed inode, owner, mode and format.
        path.write_bytes(plistlib.dumps(overrides, fmt=fmt, sort_keys=False))
