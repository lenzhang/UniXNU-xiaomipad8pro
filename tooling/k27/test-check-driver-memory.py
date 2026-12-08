#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Leo Zhang.
"""CI entry of the driver memory lint: its self-test, then the tree against the baseline (check-driver-memory.py)."""
import subprocess
import sys
from pathlib import Path

tool = Path(__file__).with_name("check-driver-memory.py")
for args in (["--self-test"], []):
    rc = subprocess.run([sys.executable, str(tool), *args]).returncode
    if rc:
        sys.exit(rc)
