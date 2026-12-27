#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Work interval instances (0201) and the work-interval privilege (0193), from the system call to the performance controller.

XNU's own sys_work_interval.c, work_interval.c, callout table and privilege check are compiled into one host program."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import os
import re
import subprocess
import tempfile

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}
HERE = Path(__file__).resolve().parent
PATCHES = HERE.parents[1] / "patches/k27"
SERIES = (("0193", "osfmk/kern/work_interval.c", "thread_group_mark_ui_critical(home_group)"),
          ("0201", "bsd/sys/work_interval.h", "WORK_INTERVAL_OPERATION_START"))
FILES = ("bsd/kern/sys_work_interval.c", "bsd/kern/kern_priv.c", "bsd/sys/priv.h", "bsd/sys/work_interval.h",
         "osfmk/arm/machine_routines.h", "osfmk/arm/machine_routines_common.c", "osfmk/i386/pmCPU.c", "osfmk/kern/machine.h",
         "osfmk/kern/thread_group.h", "osfmk/kern/work_interval.c", "osfmk/kern/work_interval.h", "osfmk/kern/workload_config.h")
FLAGS = ["-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-unused-parameter",
         "-Wno-unused-variable", "-Wno-unused-but-set-variable", "-Wno-sign-compare", "-Wno-missing-field-initializers",
         "-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
# Each must fail the test: (file, text, replacement).
MUTANTS = (
    ("osfmk/kern/work_interval.c", "\tif (operation == WORK_INTERVAL_OPERATION_START) {\n\t\tkwii_args->instance_id = 0;\n\t}\n", ""),
    ("osfmk/kern/work_interval.c", "work_interval->wi_id != kwii_args->work_interval_id", "0"),
    ("osfmk/kern/work_interval.c", "get_task_uniqueid(task) ||\n\t    work_interval->wi_creator_pidversion != get_task_version(task)", "get_task_uniqueid(task)"),
    ("osfmk/kern/work_interval.c", "work_interval->wi_creator_uniqueid != get_task_uniqueid(task) ||", "0 ||"),
    ("osfmk/kern/work_interval.c", "\tif (work_interval->wi_group != NULL) {\n\t\tthread_group_release(work_interval->wi_group);\n\t}\n", ""),
    ("bsd/kern/sys_work_interval.c", "uap->len < sizeof(instance_params)", "0"),
    ("bsd/kern/sys_work_interval.c", "\t\tif (operation == WORK_INTERVAL_OPERATION_START) {\n\t\t\terror = copyout", "\t\tif (0) {\n\t\t\terror = copyout"),
    ("bsd/kern/sys_work_interval.c", ".deadline           = instance_params.wiip_deadline", ".deadline           = instance_params.wiip_finish"),
    ("osfmk/arm/machine_routines_common.c", "\tkwii_args->instance_id = instance.instance_id;\n", ""),
    ("osfmk/arm/machine_routines_common.c", "ctl = WORK_INTERVAL_UPDATE", "ctl = WORK_INTERVAL_FINISH"),
    ("bsd/sys/work_interval.h", "\tuint64_t        wiip_start;\n\tuint64_t        wiip_finish;", "\tuint64_t        wiip_finish;\n\tuint64_t        wiip_start;"),
)


def between(source, start, end):
    at = source.index(start)
    return source[at:source.index(end, at)]


def function(source, name):
    return re.search(r"^[^\n]+\n" + name + r"\(.*?^}\n", source, re.M | re.S)[0]


def body(source):
    return re.sub(r"^#\s*include[^\n]*", "", source, flags=re.M)


def program(src):
    arm, common = src["osfmk/arm/machine_routines.h"], src["osfmk/arm/machine_routines_common.c"]
    host = (HERE / "work-interval-host.h").read_text()
    out = ["#define KERNEL 1\n#define PRIVATE 1\n#define KERNEL_PRIVATE 1\n#define XNU_KERNEL_PRIVATE 1\n#define MACH_KERNEL_PRIVATE 1",
           host]
    out += re.findall(r"^#define (?:PRIV_WORK_INTERVAL|PRIVCHECK_DEFAULT_UNPRIVILEGED_FLAG)\b.*", src["bsd/sys/priv.h"], re.M)
    out += re.findall(r"^#define THREAD_GROUP_(?:FLAGS_(?:DEFAULT|CRITICAL|STRICT_TIMERS|ABSENT)|MAXNAME)\b.*", src["osfmk/kern/thread_group.h"], re.M)
    out.append(between(arm, "struct going_on_core {", "extern void sched_perfcontrol_register_callbacks("))
    out.append(body(src["bsd/sys/work_interval.h"]))
    out.append(body(src["osfmk/kern/work_interval.h"]))
    config = src["osfmk/kern/workload_config.h"]
    out.append(between(config, "typedef struct workload_config {", "/*!"))
    out.append("static kern_return_t workload_config_get_flags(workload_config_flags_t *f) { (void)f; return KERN_FAILURE; }\n"
               "static kern_return_t workload_config_lookup_default(const char *id, workload_config_t *c) { (void)id; (void)c; return KERN_FAILURE; }\n"
               "static bool workload_config_available(void) { return false; }")
    out.append("static int mac_priv_check(kauth_cred_t c, int priv) { return PRIV_WORK_INTERVAL_OF(priv) && c->denied ? EPERM : 0; }\n"
               "static int mac_priv_grant(kauth_cred_t c, int priv) { return PRIV_WORK_INTERVAL_OF(priv) && c->entitled ? 0 : EPERM; }")
    out.append(function(src["bsd/kern/kern_priv.c"], "priv_check_cred"))
    out.append(between(common, "static void\nsched_perfcontrol_oncore_default(", "static void\nmachine_switch_populate_perfcontrol_thread_data("))
    out.append(between(common, "void\nmachine_work_interval_notify(", "void\nmachine_perfcontrol_deadline_passed("))
    prototype = re.search(r"^extern void machine_work_interval_ctl\(.*?;", src["osfmk/kern/machine.h"], re.M | re.S)
    if prototype:   # the Intel kernel's empty one agrees with the same prototype
        i386 = function(src["osfmk/i386/pmCPU.c"], "machine_work_interval_ctl")
        out += [prototype[0], "#define machine_work_interval_ctl intel_work_interval_ctl",
                prototype[0], i386, "#undef machine_work_interval_ctl"]
    out.append(body(src["osfmk/kern/work_interval.c"]))
    out.append(body(src["bsd/kern/sys_work_interval.c"]))
    out.append((HERE / "work-interval-test.c").read_text())
    return "\n".join(out)


def run(src, work):
    work.mkdir()
    (work / "host.c").write_text(program(src))
    built = subprocess.run(["clang", *FLAGS, "host.c", "-o", "host"], cwd=work, capture_output=True, text=True)
    if built.returncode:
        raise SystemExit(f"{work.name} does not compile:\n{built.stderr[:4000]}")
    return subprocess.run([work / "host"], capture_output=True, text=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("xnu", type=Path, help="read-only k27 source, before or after patches " + " and ".join(entry[0] for entry in SERIES))
    parser.add_argument("--parent", action="store_true", help="run the same tests without these patches")
    parser.add_argument("--mutants", action="store_true", help="also prove that the test catches each broken variant")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="k27-work-interval-") as tmp:
        root = Path(tmp)
        tree = root / "xnu"
        for name in FILES:
            (tree / name).parent.mkdir(parents=True, exist_ok=True)
            (tree / name).write_bytes((args.xnu / name).read_bytes())
        if not args.parent:
            for number, name, marker in SERIES:
                if marker not in (tree / name).read_text():
                    subprocess.run(["git", "--git-dir=/dev/null", "apply", next(PATCHES.glob(f"{number}-*.patch"))], cwd=tree, env=GIT_ENV, check=True)
        src = {name: (tree / name).read_text() for name in FILES}
        result = run(src, root / "real")
        print(result.stderr + result.stdout, end="")
        if result.returncode or not args.mutants:
            return result.returncode

        def mutant(item):
            index, (name, old, new) = item
            assert src[name].count(old) == 1, (name, old)
            return run({**src, name: src[name].replace(old, new)}, root / f"mutant{index}").returncode, old
        with ThreadPoolExecutor(4) as pool:
            escaped = [old for code, old in pool.map(mutant, enumerate(MUTANTS)) if code == 0]
        if escaped:
            raise SystemExit(f"mutants escaped: {escaped}")
        print(f"work intervals: {len(MUTANTS)} mutants caught")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
