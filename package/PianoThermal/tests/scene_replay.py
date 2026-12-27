# SPDX-License-Identifier: GPL-2.0-or-later
"""Host only. Run with nice -n 19 python3 -B package/PianoThermal/tests/scene_replay.py."""
from pathlib import Path
import subprocess
import tempfile

import test_thermal_stall as stall


def main():
    # Reuse the virtual clock, kernel shims and memory-backed CPUCP of W-245.
    # Place the wrapper outside the source tree copied by the harness.
    tests = Path(__file__).resolve().parent
    with tempfile.TemporaryDirectory(prefix=".scene-", dir=tests.parents[2]) as temp:
        out = Path(temp)
        stall.TESTS = out
        (out / "thermal_stall.cpp").write_text('#include "scene_host.cpp"\n')
        built = stall.build(tests.parent, out, ["-I", tests, "-O0", "-g0"])
        if built.returncode:
            raise SystemExit(built.stdout)
        replay = out / "thermal_stall"
        raise SystemExit(subprocess.run([replay]).returncode)


if __name__ == "__main__":
    main()
