#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Compile and run one fault at a time against the 0154 and delivery fixtures."""
import argparse
import importlib
from pathlib import Path
import subprocess
import tempfile

from k27_xnu_input import resolve_xnu

TIME = importlib.import_module("test-piano-timebase")
THERMAL = Path(__file__).resolve().parents[2] / "package/PianoThermal"
NEEDED_XNU_FILES = (
    "osfmk/mach/arm/traps.h",
    "osfmk/arm64/proc_reg.h",
    "osfmk/arm/cpu_capabilities.h",
    "pexpert/arm/pe_identify_machine.c",
    "osfmk/arm/commpage/commpage.c",
    "osfmk/arm64/machine_routines.c",
    "osfmk/arm/rtclock.c",
    "osfmk/kern/clock.c",
    "osfmk/arm64/sleh.c",
)

CLOCK = [
    ("counter + (counter >> 2)", "counter * 5 / 4"),
    ("counter >> 2", "counter >> 3"),
    ("num == 5 && den == 4", "num == 5 || den == 4"),
    ("return USER_TIMEBASE_NONE;", "return USER_TIMEBASE_SPEC;"),
    ("abstime * USEC_PER_SEC) / rtclock_sec_divisor", "abstime) / rtclock_usec_divisor"),
    ("+ ml_timebase_scale_num - 1", "+ 0"),
    ("return clock + timebase;", "return clock;"),
    ("return absolute + read1;", "return absolute;"),
    ("native == 1", "native == 0"),
    ('"CNTFRQ_EL0") == hardware', '"CNTFRQ_EL0") != hardware'),
    (">= ID_AA64MMFR0_EL1_ECV_EN", "> ID_AA64MMFR0_EL1_ECV_EN"),
    ("!(ctl & CNTKCTL_EL1_PL0VCTEN)", "!(ctl & CNTKCTL_EL1_PL0PCTEN)"),
    ("commpage_limit_user_timebase(type);", "commpage_limit_user_timebase(2);"),
    ("= rtclock_base_abstime;", "= rtclock_base_abstime + 1;"),
]
DELIVERY = [
    ("kRetryTop = 8", "kRetryTop = 4"),
    ("retryTop != requested_", "retryTop == requested_"),
    ("now < lastAttemptNs_", "now == lastAttemptNs_"),
    ("now - lastAttemptNs_ <", "now - lastAttemptNs_ <="),
    ("kFirstRetryNs = 2000000000ull", "kFirstRetryNs = 1000000000ull"),
    ("kMaxRetryNs = 16000000000ull", "kMaxRetryNs = 32000000000ull"),
    ("retryDelayNs_ *= 2", "retryDelayNs_ *= 1"),
    ("if (underSamples_ < 2) ++underSamples_", "underSamples_ = 2"),
    ("if (observed == requested_) retryDelayNs_ = 0;", "if (observed > requested_) retryDelayNs_ = 0;"),
    ("if (level != requested_)", "if (level == requested_)"),
    ("void missed() { underSamples_ = 0;", "void missed() {"),
]
GUARDS = [(term, f"!({term})") for term in (
    "lease", "measured == PowerSource::external", "state == PowerState::acStrong", "!dark",
    "coolRecovery", "batteryGuard", "thermal.valid", "!thermal.cut", "thermal.hotExcessDeci < 0",
)]


def exercise(source, mutations, compile_args, binary, failure):
    original = source.read_text()
    for old, new in [("", ""), *mutations]:
        if old and original.count(old) != 1:
            raise ValueError(f"ambiguous mutation in {source.name}: {old}")
        source.write_text(original.replace(old, new) if old else original)
        subprocess.run([*compile_args, "-O2", "-Wall", "-Wextra", "-Werror", "-o", binary], check=True)
        result = subprocess.run([binary], stdout=subprocess.PIPE, text=True)
        if result.returncode != (failure if old else 0) or (old and failure == 1 and "FAIL line" not in result.stdout):
            raise RuntimeError(f"{source.name}: unexpected result {result.returncode} for {old!r} -> {new!r}")
    source.write_text(original)
    print(f"{source.name}: control passed, {len(mutations)} mutations detected")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("xnu", nargs="?", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        xnu = resolve_xnu(args.xnu, NEEDED_XNU_FILES, root / "staged-xnu")
        if xnu is None:
            print("SKIP: staged k27 XNU tree not found (pass XNU or provide K27_SOURCE_REPO and K27_BASELINE_DIR)")
            return
        binary = root / "test"
        clock = root / "time.c"
        # Give assertion failures a distinct exit status without generating crash reports.
        clock.write_text(TIME.test_source(xnu).replace(
            TIME.STUBS, TIME.STUBS + "\n#undef assert\n#define assert(x) ((x) ? (void)0 : _Exit(42))\n"))
        exercise(clock, CLOCK, ["clang", "-std=c11", clock], binary, 42)
        for header in ("Governor.h", "Cluster.h", "Envelope.h"):
            (root / header).write_bytes((THERMAL / header).read_bytes())
        build = ["clang++", "-std=c++20", "-I", root, "-I", THERMAL, THERMAL / "tests/governor_delivery_host.cpp"]
        exercise(root / "Governor.h", DELIVERY, build, binary, 1)
        envelope = root / "Envelope.h"
        guards = envelope.read_text().split("inline bool allowTopRetry", 1)[1].split("{", 1)[1].split("}", 1)[0]
        exercise(envelope, [(guards, guards.replace(a, b)) for a, b in GUARDS], build, binary, 1)


if __name__ == "__main__":
    main()
