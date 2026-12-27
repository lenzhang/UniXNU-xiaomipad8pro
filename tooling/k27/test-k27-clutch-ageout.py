#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Clutch scheduler ageout and the critical groups' floor (0194), with sched_clutch.c's own functions.

This board builds sched_amp, so the file is not in its kernel; both of its variants are compiled and run here."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import os
import re
import subprocess
import tempfile

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}
HERE = Path(__file__).resolve().parent
PATCH = next((HERE.parents[1] / "patches/k27").glob("0194-*.patch"))
CLUTCH, TYPES, ARITHMETIC, GROUP = ("osfmk/kern/sched_clutch.c", "osfmk/kern/sched_clutch.h",
                                    "osfmk/kern/sched_clutch_interactivity.h", "osfmk/kern/thread_group.h")
# A division by zero is reported and counted; arm64 then goes on with 0, as the kernel does.
FLAGS = ["-std=gnu11", "-O1", "-g", "-Wall", "-Werror", "-Wno-unused-function", "-Wno-unused-variable", "-Wno-unused-but-set-variable",
         "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fsanitize-recover=integer-divide-by-zero"]
FUNCTIONS = ("sched_clutch_bucket_is_above_timeshare", "sched_clutch_interactivity_from_cpu_data",
             "sched_clutch_bucket_group_cpu_pending_adjust", "sched_clutch_ui_critical_interactivity_floor",
             "sched_clutch_bucket_group_cpu_adjust", "sched_clutch_bucket_group_thr_count_dec", "sched_clutch_bucket_group_pending_ageout",
             "sched_clutch_bucket_group_interactivity_score_calculate", "sched_clutch_thread_remove", "sched_clutch_thread_remove_internal",
             "sched_clutch_processor_queue_remove", "sched_edge_clutch_bucket_threads_drain")
# Each must fail the test: (file, text, replacement, how many places).
MUTANTS = (
    (ARITHMETIC, "\tif (total < min_window) {\n\t\ttotal = min_window;\n\t}\n", "\ttotal = blocked;\n", 1),
    (ARITHMETIC, "intervals > UINT8_MAX ? UINT8_MAX : (uint8_t)intervals", "(uint8_t)intervals", 1),
    (ARITHMETIC, "target += pending_intervals;", "target += 1;", 1),
    (CLUTCH, "((pending_delta / interactivity_delta) * interactivity_delta)", "(cpu_usage_shift * interactivity_delta)", 2),
    (CLUTCH, "mach_absolute_time(), SCHED_CLUTCH_BUCKET_OPTIONS_NONE, false)", "mach_absolute_time(), SCHED_CLUTCH_BUCKET_OPTIONS_NONE, true)", 1),
    (CLUTCH, "current_timestamp, SCHED_CLUTCH_BUCKET_OPTIONS_NONE, false)", "current_timestamp, SCHED_CLUTCH_BUCKET_OPTIONS_NONE, true)", 1),
    (CLUTCH, "current_timestamp, options, true)", "current_timestamp, options, false)", 1),
    (CLUTCH, "bucket > TH_BUCKET_SHARE_DF", "bucket > TH_BUCKET_SHARE_IN", 1),
    (CLUTCH, "return score < floor ? floor : score;", "return score;", 1),
)


def functions(source, edge):
    """The named functions in source order; of a pair for the two schedulers, the one that is built."""
    found = []
    for name in FUNCTIONS:
        bodies = list(re.finditer(r"^static[^\n;]*\n" + name + r"\([^;{]*\)\n\{.*?^}\n", source, re.M | re.S))
        if bodies:
            found.append(bodies[0 if edge or len(bodies) == 1 else 1])
    return [match[0] for match in sorted(found, key=lambda match: match.start())]


def program(src, edge):
    source, types = src[CLUTCH], src[TYPES]
    kernel = re.findall(r"^#define THREAD_GROUP_FLAGS_CRITICAL\b.*", src[GROUP], re.M)
    kernel.append(types[types.index("typedef uint64_t                        clutch_cpu_data_t;"):types.index("struct sched_clutch_bucket {")].rsplit("/*", 1)[0])
    kernel.append(types[types.index("typedef union sched_clutch_counter_time {"):types.index("/* Clutch lifecycle management */")])
    kernel += re.findall(r"^#define SCHED_CLUTCH_(?:INVALID_TIME_32|BUCKET_GROUP_(?:INTERACTIVE_PRI_DEFAULT|ADJUST_RATIO|PENDING_INVALID))\b.*", source, re.M)
    kernel += re.findall(r"^static uint(?:8|64)_t sched_clutch_(?:bucket_group_(?:interactive_pri|adjust_threshold|pending_delta)|thread_quantum)\b[^;]*;", source, re.M)
    if ARITHMETIC in src:
        kernel.append(src[ARITHMETIC])
    kernel += re.findall(r"^static void sched_clutch_thread_remove(?:_internal)?\([^\n]*;", source, re.M)
    kernel += functions(source, edge)
    return f"#define CONFIG_SCHED_EDGE {edge}\n" + (HERE / "clutch-ageout-test.c").read_text().replace("\nKERNEL_SOURCES\n", "\n" + "\n".join(kernel))


def run(src, edge, work):
    work.mkdir()
    (work / "host.c").write_text(program(src, edge))
    built = subprocess.run(["clang", *FLAGS, "host.c", "-o", "host"], cwd=work, capture_output=True, text=True)
    if built.returncode:
        raise SystemExit(f"{work.name} does not compile:\n{built.stderr[:4000]}")
    result = subprocess.run([work / "host"], capture_output=True, text=True)
    return result.returncode or "runtime error" in result.stderr, result.stderr + result.stdout


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("xnu", type=Path, help="read-only k27 source, before or after patch 0194")
    parser.add_argument("--parent", action="store_true", help="run the same tests without the patch")
    parser.add_argument("--mutants", action="store_true", help="also prove that the test catches each broken variant")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="k27-clutch-ageout-") as tmp:
        root = Path(tmp)
        tree = root / "xnu"
        (tree / "osfmk/kern").mkdir(parents=True)
        for name in (CLUTCH, TYPES, ARITHMETIC, GROUP):
            if (args.xnu / name).exists():
                (tree / name).write_bytes((args.xnu / name).read_bytes())
        if not args.parent and not (tree / ARITHMETIC).exists():
            subprocess.run(["git", "--git-dir=/dev/null", "apply", PATCH], cwd=tree, env=GIT_ENV, check=True)
        src = {name: (tree / name).read_text() for name in (CLUTCH, TYPES, ARITHMETIC, GROUP) if (tree / name).exists()}
        failed = False
        for edge in (0, 1):
            code, output = run(src, edge, root / f"edge{edge}")
            print(output, end="")
            failed |= bool(code)
        if failed or not args.mutants:
            return int(failed)

        def mutant(item):
            index, (name, old, new, places) = item
            assert src[name].count(old) == places, (name, old)
            changed = {**src, name: src[name].replace(old, new)}
            return any(run(changed, edge, root / f"mutant{index}-{edge}")[0] for edge in (1, 0)), old
        with ThreadPoolExecutor(4) as pool:
            escaped = [old for caught, old in pool.map(mutant, enumerate(MUTANTS)) if not caught]
        if escaped:
            raise SystemExit(f"mutants escaped: {escaped}")
        print(f"clutch ageout: {len(MUTANTS)} mutants caught")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
