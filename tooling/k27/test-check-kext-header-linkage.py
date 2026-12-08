#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""CI entry of the kext header linkage check: its self-test, then the lint over package/**/*.h, then (only with a pinned k27 tree
in the environment, which scripts/ci/self-tests.py never has: that part prints SKIP) the object check (check-kext-header-linkage.py)."""
import subprocess
import sys
from pathlib import Path

tool = Path(__file__).with_name("check-kext-header-linkage.py")
for args in (["--self-test"], []):
    rc = subprocess.run([sys.executable, str(tool), *args]).returncode
    if rc:
        sys.exit(rc)
