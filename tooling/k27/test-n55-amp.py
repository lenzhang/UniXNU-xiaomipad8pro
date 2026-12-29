#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Replay N55 against a read-only k273 export through 0186 or through N55."""
import argparse
import importlib.util
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

from k27_xnu_input import resolve_xnu
import os

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

ROOT = Path(__file__).resolve().parents[2]
HERE = ROOT / 'tests/full-spm-1227'
K = 'osfmk/kern/'
SPEC = importlib.util.spec_from_file_location('ui', ROOT / 'tooling/k27/test-k27-ui-critical-groups.py')
ui = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(ui)
FILES = {*ui.FILES, 'bsd/kern/kern_priv.c', 'bsd/kern/sys_work_interval.c',
         *(K + name for name in ('sched_amp.c', 'sched_clutch.c', 'sched_clutch.h',
                                 'thread.h', 'priority.c', 'sched_prim.c', 'sched.h', 'circle_queue.h'))}
PATCHES = sorted((ROOT / 'patches/k27').glob('*-k27-n55-*.patch'))
ADDED = [K + name for name in ('piano_amp_interactivity.h', 'piano_amp_interactivity.inc',
                                 'sched_clutch_interactivity.h')]


def functions(src, names):
    return '\n'.join(re.search(r'^\w[^\n]*\n' + name + r'\([^;]*?\)\n\{.*?^}', src, re.M | re.S)[0]
                     for name in names.split())


def fixture(name):
    return (HERE / name).read_text()


def compositor(files):
    wi = files[ui.INTERVAL]
    ctl = files['bsd/kern/sys_work_interval.c']
    # Reuse the timer and group stand-ins from 0104's host test.
    stubs = ui.STUBS.replace('struct thread {', 'struct thread { void *th_work_interval;')
    stubs = stubs.replace('struct work_interval {', '''struct work_interval {
        uint64_t wi_id, wi_creator_uniqueid, wi_creator_pidversion;
        int wi_port, wi_ref_count[1];''')
    macros = re.findall(r'^#define WORK_INTERVAL_FLAG_(?:UNRESTRICTED|JOINABLE|IGNORED)\s+.*',
                        files[ui.WI_FLAGS], re.M)
    deferred = '\n'.join([
        'static uint32_t set_workload_group(struct work_interval *work_interval,',
        'thread_t setter, bool wc_avail, bool found, uint32_t tg_flags) {',
        'struct thread_group *tg; if (!found) {',
        ui.region(wi, '\t\tif (!wc_avail) {\n\t\t\ttg_flags', '\n#endif').replace('current_thread()', 'setter'),
        '}', ui.region(wi, '\t\t\ttg = thread_group_create_and_retain(tg_flags', '\n\n\t\t\tchar tgname'),
        'return tg->tg_flags; }'])
    return '\n'.join([
        ui.flag_definitions(files), *macros, stubs,
        functions(files[ui.GROUP], 'thread_group_valid_flags thread_group_mark_ui_critical'),
        ui.function(files[ui.TIMER], 'timer_compute_leeway'),
        fixture('interval_stubs.h'), ui.function(files['bsd/kern/kern_priv.c'], 'priv_check_cred'),
        functions(wi, 'work_interval_deallocate work_interval_default_thread_group_flags kern_work_interval_create'),
        'static int create(uint32_t flags_in) { int error, kret;\n'
        'struct work_interval_create_params create_params = {.wicp_create_flags = flags_in};\n'
        'struct kern_work_interval_create_args create_args;',
        ui.region(ctl, '\t\tuint32_t flags = create_params.wicp_create_flags;', '\t\tcreate_params = (struct'),
        'return 0; }', deferred, fixture('interval.c')])


def clutch(files, edge):
    src = files[K + 'sched_clutch.c']
    hdr = files[K + 'sched_clutch.h']
    start = [m.start() for m in re.finditer('^sched_clutch_bucket_group_thr_count_inc\\(', src, re.M)]
    path = src[src.rindex('static void', 0, start[0 if edge else 1]):]
    revised = 'sched_clutch_ui_critical_interactivity_floor' in src
    adjust = 'sched_clutch_ui_critical_interactivity_floor' if revised else 'sched_clutch_bucket_group_cpu_pending_adjust'
    return '\n'.join([
        fixture('common.h'), f'#define CONFIG_SCHED_EDGE {int(edge)}',
        '#include <kern/sched_clutch_interactivity.h>\n#define REVISED 1' if revised else '',
        ui.region(hdr, 'typedef uint64_t                        clutch_cpu_data_t;', '} sched_clutch_bucket_cpu_data_t;')
        + '} sched_clutch_bucket_cpu_data_t;',
        ui.region(hdr, 'typedef union sched_clutch_counter_time {', ' sched_clutch_counter_time_t;')
        + ' sched_clutch_counter_time_t;', fixture('clutch_stubs.h'),
        functions(src, f'sched_clutch_interactivity_from_cpu_data {adjust} sched_clutch_bucket_group_cpu_adjust'),
        functions(path, 'sched_clutch_bucket_group_thr_count_inc sched_clutch_bucket_group_thr_count_dec '
                        'sched_clutch_bucket_group_pending_ageout'),
        ui.function(src, 'sched_clutch_bucket_group_interactivity_score_calculate'), fixture('clutch.c')])


def amp(files):
    src = files[K + 'sched_amp.c']
    pri = files[K + 'priority.c']
    circle = files[K + 'circle_queue.h']
    revised = 'piano_amp_interactivity.inc' in src
    # Preserve XNU's actual circle links, scheduler tick consumption, queue operations and AMP callers.
    return '\n'.join([
        ui.flag_definitions(files), '#define AMP_REPLAY 1',
        fixture('common.h'), '#define REVISED 1' if revised else '', fixture('amp_stubs.h'),
        ui.region(circle, 'typedef struct circle_queue_head', '/* returns if the destination queue'),
        ui.region(circle, '#define cqe_element(', '/* Peek at the next element'),
        fixture('runq.h'), ui.region(files[K + 'sched.h'], '#define sched_tick_delta(', '\nMACRO_END') + '\nMACRO_END',
        functions(files[K + 'sched_prim.c'], 'run_queue_enqueue run_queue_dequeue run_queue_remove run_queue_peek'),
        ui.function(files[ui.GROUP], 'piano_amp_group') if revised else '',
        '#include <kern/piano_amp_interactivity.inc>' if revised else '',
        functions(files[ui.GROUP], 'thread_group_valid_flags thread_group_mark_ui_critical '
                                   'thread_set_resolved_thread_group'),
        ui.function(files[ui.INTERVAL], 'work_interval_default_thread_group_flags'),
        ui.region(files[K + 'sched.h'], '#define SCHED_DECAY_TICKS', '\n};') + '\n};',
        ui.region(pri, 'const struct shift_data', '\n};') + '\n};',
        functions(pri, 'sched_incr_bucket sched_decr_bucket sched_run_incr sched_run_decr '
                       'sched_update_thread_bucket lightweight_update_priority update_priority'),
        functions(src, 'amp_main_runq amp_bound_runq amp_runq_for_thread sched_amp_processor_enqueue '
                       'sched_amp_processor_queue_remove sched_amp_processor_queue_shutdown sched_amp_choose_thread'),
        fixture('amp.c')])


def run(xnu, parent, scratch):
    for name in FILES | set(ADDED):
        if name in ADDED and not (xnu / name).exists():
            continue
        (scratch / name).parent.mkdir(exist_ok=True, parents=True)
        shutil.copyfile(xnu / name, scratch / name)
    installed = (scratch / ADDED[0]).is_file()
    apply = ['git', '--git-dir=/dev/null', 'apply', '--no-index', '--whitespace=error-all']
    if installed:
        for patch in reversed(PATCHES):
            subprocess.run([*apply, '--reverse', patch], cwd=scratch, check=True, env=GIT_ENV)
    before = {name: (scratch / name).read_bytes() for name in FILES}
    if not parent:
        for patch in PATCHES:
            subprocess.run([*apply, patch], cwd=scratch, check=True, env=GIT_ENV)
        if installed:
            for name in FILES | set(ADDED):
                assert (scratch / name).read_bytes() == (xnu / name).read_bytes(), name
    files = {name: (scratch / name).read_text() for name in FILES}
    suites = {'interval': compositor(files), 'clutch': clutch(files, False),
              'edge': clutch(files, True), 'amp': amp(files)}
    failed = 0
    for name, text in suites.items():
        code = scratch / (name + '.c')
        binary = scratch / name
        code.write_text(text)
        subprocess.run(['nice', '-n', '19', 'clang', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror',
                        '-Wno-unused-function', '-Wno-sign-compare', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-I', HERE, '-I', scratch / 'osfmk', '-I', scratch / K, code, '-o', binary], check=True)
        failed += subprocess.run(['nice', '-n', '19', binary]).returncode != 0
    if not parent:
        for patch in reversed(PATCHES):
            subprocess.run([*apply, '--reverse', patch], cwd=scratch, check=True, env=GIT_ENV)
        assert all((scratch / name).read_bytes() == data for name, data in before.items())
        assert not any((scratch / name).exists() for name in ADDED)
        print('N55 round trip byte-identical')
    return int(failed != 0)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('xnu', nargs='?', type=Path)
    parser.add_argument('--parent', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(dir=ROOT / 'private', prefix='n55-') as tmp:
        stage = Path(tmp)
        source = resolve_xnu(args.xnu, sorted(FILES | set(ADDED)), stage / 'source')
        if source is None:
            print('SKIP: N55 requires the pinned k273 XNU and baseline inputs')
            raise SystemExit(0)
        raise SystemExit(run(source, args.parent, stage))
