#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Replay the 0150, 0151, 0153 and 0181 AMP launch policies from a staged k27 XNU."""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

from k27_xnu_input import resolve_xnu

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

HERE = Path(__file__).resolve().parent
NEEDED_XNU_FILES = (
    "osfmk/kern/sched_amp.c",
    "osfmk/kern/sched_amp_common.c",
    "osfmk/kern/sched_prim.c",
    "osfmk/kern/processor.h",
    "osfmk/kern/processor.c",
    "osfmk/kern/piano_prime_idle.h",
    "osfmk/kern/priority.c",
    "bsd/dev/arm64/sysctl.c",
)
PATCH = HERE.parents[1] / "patches/k27/0151-k27-piano-oryon-prime-pull.patch"
STATS = PATCH.with_name("0153-k27-piano-oryon-prime-stats.patch")
CENSUS = PATCH.with_name("0157-k27-piano-vmfault-census.patch")
WS_TIME = PATCH.with_name("0180-k27-piano-ws-main-cpu-time.patch")
FIXED = PATCH.with_name("0181-k27-piano-prime-pull-fixed-priority.patch")
MTHP = PATCH.with_name("0158-k27-piano-mthp64k-zerofill-hint.patch")


def function(source, name):
    # File-scope return type, function signature and final unindented brace.
    m = re.search(r"^[\w *]+\n" + name + r"\([^;{]*\)\n\{.*?^\}", source, re.M | re.S)
    if not m:
        raise ValueError(f"missing definition of {name}")
    return m[0] + "\n"


def extract(kern, patched):
    def read(name):
        return (kern / name).read_text()

    prim, amp, common = map(read, ["sched_prim.c", "sched_amp.c", "sched_amp_common.c"])
    stats = "piano_oryon_prime_stats" in amp
    parts = [f"#define PATCHED {int(patched)}\n#define STATS {int(stats)}\n"
             f"#define WS_TIME {int('piano_oryon_ws_time' in amp)}\n#define FIXED_PULL {int('k27 0181' in amp)}\n"]
    for source, functions in [
        (read("processor.h"), "change_locked_pset next_pset"),
        (read("processor.c"), "pset_available_cpumap pset_update_processor_state"),
        (read("priority.c"), "sched_update_thread_bucket"),
        (prim, "pset_available_cpu_count pset_is_recommended sched_pick_idle_cpu "
               "sched_pick_idle_prime_processor sched_pick_idle_processor sched_ipi_deferred_policy "
               "sched_ipi_policy"),
        (common, "sched_amp_ipi_policy sched_amp_choose_node sched_amp_steal_thread_enabled"),
        (prim, "sched_ipi_action"),
        (common, "sched_amp_balance"),
        (amp, "amp_main_runq amp_bound_runq amp_runq_for_thread sched_amp_processor_enqueue "
              "sched_amp_choose_thread sched_amp_processor_csw_check sched_amp_runq_count"),
        (prim, "choose_processor choose_next_pset choose_starting_pset"),
    ]:
        parts.extend(function(source, f) for f in functions.split())
    parts.append(amp[amp.index("TUNABLE(int, piano_oryon_"):amp.index("#endif /* ARM64_BOARD_CONFIG_BCM2837 */")])
    for source, functions in [
        (amp, "sched_amp_pset_init pcores_recommended sched_amp_thread_avoid_processor sched_amp_choose_processor"),
        (amp, "sched_amp_processor_queue_remove"),
        (prim, "csw_check_locked csw_check processor_setrun thread_setrun "
               "thread_allowed_for_handoff thread_go thread_run_queue_remove "
               "thread_run_queue_remove_for_handoff thread_prepare_for_handoff"),
    ]:
        parts.extend(function(source, f) for f in functions.split())

    # Exercise the actual switch hook and the idle tail without kernel stacks.
    dispatch = function(prim, "thread_dispatch")
    after = dispatch.split("processor->starting_pri = self->sched_pri;", 1)[1].split("thread_unlock(self);", 1)[0]
    select = function(prim, "thread_select")
    idle = select.split("so set this processor idle if it was running.", 1)[1].split("*/", 1)[1]
    idle = idle.split("KTRC(", 1)[0]
    balance = re.search(r"\.processor_balance\s*=\s*(\w+)", amp)[1]
    parts.append(f"""
#define sched_amp_processor_balance {balance}
static void on_core(processor_t processor, thread_t self)
{{
    CHECK(processor == current && self == current_thread());
    thread_lock(self);
{after}
    thread_unlock(self);
}}
static void idle_tail(processor_t processor)
{{
    processor_set_t pset = processor->processor_set;
    pset_assert_locked(pset);
    {idle}
}}
""")
    if stats:
        # BSD sees the board AMP flag but not the osfmk __AMP__ alias.
        sysctl = (kern.parents[1] / "bsd/dev/arm64/sysctl.c").read_text()
        end = sysctl.index("extern uint64_t piano_prime_idle_picks;")
        start = sysctl.rindex("#if defined(ARM64_BOARD_CONFIG_BCM2837)", 0, end)
        parts.append("#undef __AMP__\n" + sysctl[start:end] + "#endif\n")
    return "\n".join(parts)


def run(kern, patched, mutants):
    code = extract(kern, patched)
    path = kern / "staged.h"
    exe = kern / "replay"
    flags = [os.environ.get("CC", "clang"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
             "-I", kern, HERE / "prime-pull-test.c", "-o", exe]
    if not patched:
        # Localize the upstream dead-store diagnostic to the 0150 function.
        body = function(code, "sched_amp_choose_thread")
        code = code.replace(body, '#pragma clang diagnostic push\n'
                            '#pragma clang diagnostic ignored "-Wunused-but-set-variable"\n'
                            + body + '#pragma clang diagnostic pop\n')
    path.write_text(code)
    for mode in [["-O2"], ["-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"]]:
        subprocess.run(flags + mode, check=True)
        subprocess.run([exe], check=True, timeout=15)
    if not mutants:
        return
    changes = [
        ("tie only", "sched_pick_idle_cpu(pset, candidates, -1, false)", "lsb_first(candidates & 128)"),
        ("skip locked probe", "bool verify = probe ==", "bool verify = false && probe =="),
        ("pull by default", '"piano-oryon-prime-pull", 0', '"piano-oryon-prime-pull", 1'),
        ("binding", "thread->bound_processor != PROCESSOR_NULL ||", "false ||"),
        ("affinity", "thread->affinity_set != AFFINITY_SET_NULL) {\n\t\treturn PROCESSOR_SET_NULL", "false) {\n\t\treturn PROCESSOR_SET_NULL"),
        ("pset binding", "thread->th_bound_pset_id != THREAD_BOUND_PSET_NONE", "false"),
        ("RT", "thread->sched_pri >= BASEPRI_RTQUEUES || (thread->state", "false || (thread->state"),
        ("capacity", "bit_count(idle) > bit_count(piano_pull_pending)", "bit_count(idle) >= bit_count(piano_pull_pending)"),
        ("missed wake", "ast_on(AST_PREEMPT);", "(void)0;"),
        ("retry loop", "thread->last_made_runnable_time > thread->last_run_time", "true"),
        ("idle retry", "&& became_idle)", "&& true)"),
        ("no delivery", "sched_ipi_perform(dst, ipi);", "(void)ipi;"),
        ("missing request", "bit_set(piano_pull_pending, id);", "bit_clear(piano_pull_pending, id);"),
        ("ignored busy", "else if (piano_oryon_idle_map(piano_prime_pset))", "else if (true)"),
        ("duplicate AST", "~os_atomic_load(&base->pending_AST_PREEMPT_cpu_mask, relaxed)", "UINT64_MAX"),
        ("stale request", "bit_clear(piano_pull_pending, cpu);", "(void)cpu;"),
        ("migration", "prime_mask & ~pset->perfcontrol_cpu_migration_bitmask", "prime_mask"),
        ("d0 ownership", "pset_lock(base);\n\tbit_clear(piano_pull_pending", "(void)base;\n\tbit_clear(piano_pull_pending"),
        ("send under lock", "pset_unlock(base);\n\t\t\t\tsched_ipi_perform(dst, ipi);",
         "sched_ipi_perform(dst, ipi);\n\t\t\t\tpset_unlock(base);"),
        ("lock order", "pset_unlock(current_pset);", "(void)current_pset;"),
    ]
    if "#define STATS 1" in code:
        changes += [
            ("stats default", '"piano-oryon-prime-stats", 0', '"piano-oryon-prime-stats", 1'),
            ("off control", "prime_pull || piano_oryon_prime_stats", "prime_pull"),
            ("raw readback", "int enabled = piano_oryon_pull_enabled()", "int enabled = piano_oryon_prime_pull"),
            ("missed negative", "bool negative = __improbable(piano_oryon_prime_stats)", "bool negative = false"),
            ("false recovery", "if (idle != PROCESSOR_NULL) {\n\t\t\t\tos_atomic_inc(&c->recovered",
             "if (true) {\n\t\t\t\tos_atomic_inc(&c->recovered"),
            ("wrong issuer", "piano_counts[current_processor()->cpu_id]", "piano_counts[0]"),
            ("unconditional idle", "if (piano_oryon_idle_map(piano_prime_pset)) {\n\t\t\t\tos_atomic_inc",
             "if (true) {\n\t\t\t\tos_atomic_inc"),
            ("no IPI count", "processor->cpu_id].ipi", "processor->cpu_id].prime"),
            ("no AST count", "cpu].local", "cpu].base"),
            ("no review", "processor->cpu_id].review", "processor->cpu_id].base"),
            ("stats terminator", "buf, used + 1", "buf, used"),
            ("stats truncation", "80 + 256 * MAX_CPUS", "80 + 64 * MAX_CPUS"),
        ]
    if "#define WS_TIME 1" in code:
        changes += [
            ("any thread timed", "(thread_t)(void *)queue_first(&task->threads) == thread", "true"),
            ("any task timed", "task->max_priority == MAXPRI_RESERVED", "true"),
            ("open interval", "t->since = 0;", "(void)0;"),
        ]
    if "#define FIXED_PULL 1" in code:
        changes += [
            ("fixed left out", "thread->th_sched_bucket == TH_BUCKET_FIXPRI &&", "false &&"),
            ("kernel threads join", "get_threadtask(thread) != kernel_task", "true"),
            ("low fixed joins", "thread->sched_pri >= BASEPRI_DEFAULT", "true"),
            ("lowest CPU first", "processor_array[next]->current_pri > processor_array[id]->current_pri", "false"),
            ("last of equals", "processor_array[next]->current_pri > ", "processor_array[next]->current_pri >= "),
        ]
    for name, old, new in changes:
        if old not in code:
            raise ValueError(f"mutation site missing for {name}")
        path.write_text(code.replace(old, new, 1))
        subprocess.run(flags + ["-O0"], check=True)
        result = subprocess.run([exe], capture_output=True, timeout=5)
        if result.returncode != 42:
            raise RuntimeError(f"{name} escaped or crashed ({result.returncode})")
        print("caught", name, result.stderr.decode().strip())
    print(f"{len(changes)} mutants caught")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("xnu", nargs="?", type=Path)
    parser.add_argument("--no-mutants", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as scratch:
        root = Path(scratch)
        xnu = resolve_xnu(args.xnu, NEEDED_XNU_FILES, root / "staged-xnu")
        if xnu is None:
            print("SKIP: staged k27 XNU tree not found (pass XNU or provide K27_SOURCE_REPO and K27_BASELINE_DIR)")
            return
        kern = root / "osfmk/kern"
        kern.mkdir(parents=True)
        for name in ["sched_amp.c", "sched_amp_common.c", "sched_prim.c", "processor.h", "processor.c",
                     "piano_prime_idle.h", "priority.c"]:
            shutil.copyfile(xnu / "osfmk/kern" / name, kern / name)
        bsd = root / "bsd/dev/arm64"
        bsd.mkdir(parents=True)
        shutil.copyfile(xnu / "bsd/dev/arm64/sysctl.c", bsd / "sysctl.c")
        apply = ["git", "-C", root, "--git-dir=/dev/null", "apply"]
        # Replay 0150 through 0181 with their original queue representation.
        # test-n55-amp.py exercises the later group accounting and chooser.
        if "piano_amp_interactivity.inc" in (kern / "sched_amp.c").read_text():
            amp_patch, = PATCH.parent.glob("*-k27-n55-amp-interactivity.patch")
            subprocess.run([*apply, "--reverse", "--include=osfmk/kern/sched_amp.c",
                            "--include=osfmk/kern/priority.c", amp_patch], check=True, env=GIT_ENV)
        # Newest first: 0181 and 0180 sit on top of 0153.
        for marker, patch in (("k27 0181", FIXED), ("piano_oryon_ws_time", WS_TIME)):
            if marker in (kern / "sched_amp.c").read_text():
                subprocess.run([*apply, "--reverse", patch], env=GIT_ENV, check=True)
        # The mTHP sysctls are nested in the census hunk. Undo them first,
        # only in the temporary BSD fixture used to reconstruct 0153.
        sysctls = (bsd / "sysctl.c").read_text()
        for marker, patch in (("sysctl_piano_mthp64k", MTHP), ("sysctl_piano_vmfault_census", CENSUS)):
            if marker in sysctls:
                subprocess.run([*apply, "--reverse", "--include=bsd/dev/arm64/sysctl.c", patch], env=GIT_ENV, check=True)
        if "piano_oryon_prime_stats" in (kern / "sched_amp.c").read_text():
            subprocess.run([*apply, "--reverse", STATS], env=GIT_ENV, check=True)
        if "piano_oryon_prime_pull" in (kern / "sched_amp.c").read_text():
            subprocess.run([*apply, "--reverse", PATCH], env=GIT_ENV, check=True)
        run(kern, False, False)
        subprocess.run([*apply, PATCH], env=GIT_ENV, check=True)
        run(kern, True, False)
        subprocess.run([*apply, STATS], env=GIT_ENV, check=True)
        run(kern, True, False)
        for patch in (WS_TIME, FIXED):
            if patch.is_file():     # each can be dropped from the end of the series
                subprocess.run([*apply, patch], env=GIT_ENV, check=True)
                run(kern, True, False)
        if not args.no_mutants:
            run(kern, True, True)


if __name__ == "__main__":
    main()
