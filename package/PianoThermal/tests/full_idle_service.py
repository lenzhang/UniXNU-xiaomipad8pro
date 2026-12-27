# SPDX-License-Identifier: GPL-2.0-or-later
"""Replay the platform function, registration and channel writes against a private source export."""
from pathlib import Path
import subprocess
import sys
import tempfile

import test_thermal_stall as stall

tests = Path(__file__).resolve().parent
thermal = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else tests.parent
stall.PACKAGE = thermal.parent
with tempfile.TemporaryDirectory(prefix='full-idle-service-') as tmp:
    work = Path(tmp)
    stall.TESTS = work
    (work / 'thermal_stall.cpp').write_text('#include "full_idle_service.cpp"\n')
    result = stall.build(thermal, work, ['-I', tests, '-O0', '-g0'])
    if result.returncode:
        raise SystemExit(result.stdout)
    raise SystemExit(subprocess.run([work / 'thermal_stall']).returncode)
