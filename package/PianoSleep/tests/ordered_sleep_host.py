# SPDX-License-Identifier: GPL-2.0-or-later
"""Apply the ordered PM sources to a private export and exercise the actual functions.

With a local XNU export at the input of 0061, include the original XNU
integration files too. By default use the complete patch-created sources
and the vm_init_before_launchd context carried by 0105. No checkout needed.
"""
import argparse
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile
import os

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

here = Path(__file__).resolve().parent
root = here.parents[2]
patches = root / "patches/k27"
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("xnu", type=Path, nargs="?")
parser.add_argument("--break-gate", action="store_true", help="negative control, promote on timeout")
parser.add_argument("--break-role", action="store_true", help="negative control, ignore source role")
args = parser.parse_args()


def apply(dest):
    vm = "osfmk/vm/vm_resident.c"
    files = {"osfmk/kern/piano_prime_idle.h"}
    files.update("osfmk/arm64/piano_" + f for f in (
        "pm.c", "pm.h", "pm_policy.h", "s2idle_policy.h", "guard_policy.h", "guard_dump.h",
        "sleep_next_policy.h", "rpmh.h", "pdc.h", "ipcc.h", "pm_blockers.h", "sleep_sched_policy.h", "cpuidle_gate_policy.h",
        "cpuidle_wake_policy.h", "cpuidle_prime_policy.h", "halt_record.h", "halt_trace.h",
        "halt_cause_policy.h", "idle_phase.h"))
    if args.xnu:
        for name in (vm, "osfmk/arm64/machine_routines.c", "osfmk/arm/model_dep.c", "bsd/dev/arm64/sysctl.c"):
            files.add(name)
            (dest / name).parent.mkdir(parents=True, exist_ok=True)
            (dest / name).write_bytes((args.xnu / name).read_bytes())
    else:
        # Reuse the six unchanged lines around the memory row. No invented VM code.
        hunk = next(patches.glob("0105-*.patch")).read_text().split("@@ vm_init_before_launchd(void)\n")[1]
        (dest / vm).parent.mkdir(parents=True)
        (dest / vm).write_text("".join(line[1:] for line in hunk.splitlines(True) if line.startswith(" ")))
    applied = []
    for patch in sorted(patches.glob("[0-9][0-9][0-9][0-9]-*.patch")):
        n = int(patch.name[:4])
        if n < 61:
            continue
        paths = set(re.findall(r"^\+\+\+ b/(\S+)", patch.read_text(), re.M))
        selected = paths & files
        if not args.xnu and n in (105, 140):
            selected.add(vm)
        if not selected:
            continue
        sp.run(["git", f"--git-dir={dest / '.git'}", "apply", "--no-index", "--whitespace=nowarn",
                *("--include=" + f for f in sorted(selected)), patch], cwd=dest, check=True, env=GIT_ENV)
        applied.append(n)
    print("ordered", len(files | {vm}), "paths", *applied, flush=True)
    assert {61, 62, 88, 101, 105, 140, 141, 150, 162, 182, 183, 184, 185, 186, 205, 206, 207} <= set(applied)
    for file in files:
        assert (dest / file).is_file(), file


with tempfile.TemporaryDirectory() as tmp:
    dest = Path(tmp).resolve()
    apply(dest)
    arm = dest / "osfmk/arm64"
    for enabled, file, old, new in (
        (args.break_gate, "piano_cpuidle_gate_policy.h", "return PIANO_GATE_WARN;",
         "g->decided = true; return PIANO_GATE_RAISE_UP;"),
        (args.break_role, "piano_pm.c", " || !(port[0] & 0x0e)", ""),
    ):
        if enabled:
            path = arm / file
            src = path.read_text()
            assert src.count(old) == 1
            path.write_text(src.replace(old, new))
    results = [sp.run([sys.executable, here / "wake_host.py", dest, test]).returncode for test in ("idle", "supply")]
    if args.xnu:
        for test in ("test-piano-halt-cause.py", "test-piano-idle-phase.py"):
            sp.run([sys.executable, root / "tooling/k27/piano-pm" / test, dest], check=True)
    sys.exit(int(any(results)))
