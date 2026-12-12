#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the lint fixtures, tracked headers and, when available, native compile inputs."""
import subprocess
import sys
from pathlib import Path

tool = Path(__file__).with_name("check-kext-header-linkage.py")
for args in (["--self-test"], []):
    rc = subprocess.run([sys.executable, str(tool), *args]).returncode
    if rc:
        sys.exit(rc)
