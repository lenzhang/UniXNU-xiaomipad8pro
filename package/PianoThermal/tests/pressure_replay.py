# SPDX-License-Identifier: GPL-2.0-or-later
"""Host only. Run with nice -n 19 python3 -B package/PianoThermal/tests/pressure_replay.py."""
from pathlib import Path
import subprocess
import tempfile

import test_thermal_stall as stall


def main():
    # Reuse the virtual clock, kernel shims and memory-backed CPUCP of W-245.
    # Place the wrapper outside the source tree copied by the harness.
    tests = Path(__file__).resolve().parent
    with tempfile.TemporaryDirectory(prefix=".pressure-", dir=tests.parents[2]) as temp:
        out = Path(temp)
        # Resolve both ../include paths to the harness copy of PianoGpuBattery.h.
        (out / "include").symlink_to(out / "package/include")
        (out / "gpu/board").mkdir(parents=True)
        gpu = tests.parents[1] / "PianoA830/board/PianoGpuCeiling.h"
        (out / "gpu/board" / gpu.name).write_bytes(gpu.read_bytes())
        stall.TESTS = out
        (out / "thermal_stall.cpp").write_text('#include "pressure_host.cpp"\n')
        built = stall.build(tests.parent, out, ["-I", tests, "-O0", "-g0"])
        if built.returncode:
            raise SystemExit(built.stdout)
        replay = out / "thermal_stall"
        raise SystemExit(subprocess.run([replay]).returncode)


if __name__ == "__main__":
    main()
