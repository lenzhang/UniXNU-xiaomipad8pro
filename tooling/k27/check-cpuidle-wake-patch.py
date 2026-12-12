#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Source checks of k27 0150 (piano-cpuidle's CPU_SUSPEND wake guard: gate, ceiling, burst hysteresis) on the patch's kernel lines.

The host test of the decisions is tooling/k27/piano-pm/test_piano_cpuidle_wake_policy.c; this checks that piano_pm.c uses them
where they matter: the gate reads this CPU's processor state, its cpu_signal (without SIGPdisabled) and ISR_EL1 after the state
choice and right before the CPU_SUSPEND, and a gated entry gives back the idle-mask bit piano_idle_pick set; the ceiling bounds
the timer that fires now (cpu_idle_pop, else rtcPop) through ml_set_decrementer before the CPU_SUSPEND; the burst hysteresis caps
the level before the state choice and the history is fed after the idle with ret's residency; piano_idle_do (the s2idle park
loops' path) is untouched; the three boot arguments and the four sysctls exist; no ICC register is read by the new code.

  check-cpuidle-wake-patch.py PATCH
"""
import re
import sys
from pathlib import Path

FILES = {'bsd/dev/arm64/sysctl.c', 'osfmk/arm64/piano_cpuidle_wake_policy.h', 'osfmk/arm64/piano_pm.c',
         'osfmk/arm64/piano_pm.h'}


def file_hunks(text, path):
    """The post-image lines (context and added) of PATH's hunks, and its added lines alone."""
    out, added, current, inside = [], [], None, False
    for line in text.splitlines():
        if line.startswith('diff --git '):
            current, inside = line.split(' b/', 1)[1], False
            continue
        if current != path:
            continue
        if line.startswith('@@'):
            inside = True
            continue
        if not inside or line.startswith('+++') or line.startswith('---'):
            continue
        if line[:1] in (' ', '+'):
            out.append(line[1:])
            if line[:1] == '+':
                added.append(line[1:])
    return out, added


def function_body(lines, name):
    """The lines of the function NAME (from its name at column 0 to the closing brace at column 0), or []."""
    for i, line in enumerate(lines):
        if line.startswith(f'{name}('):
            for j in range(i, len(lines)):
                if lines[j] == '}':
                    return lines[i:j + 1]
    return []


def main():
    text = Path(sys.argv[1]).read_text()
    failures = []

    def need(cond, what):
        if not cond:
            failures.append(what)

    touched = set(re.findall(r'^\+\+\+ b/(\S+)', text, re.M))
    need(touched == FILES, f'0150 touches {sorted(touched)}, not exactly piano_pm.c, piano_pm.h, sysctl.c and its policy header')
    removed = [line[1:] for line in text.splitlines() if line.startswith('-') and not line.startswith('---')]
    pm, pm_added = file_hunks(text, 'osfmk/arm64/piano_pm.c')
    added = '\n'.join(pm_added)

    enter = function_body(pm, 'piano_cpuidle_enter')
    need(enter, 'piano_cpuidle_enter is not in the patch')
    body = '\n'.join(enter)

    def at(pattern):
        m = re.search(pattern, body)
        return m.start() if m else -1

    do_at = at(r'piano_idle_do\(cdp, pc, level, param, t0, true\)')
    pick_at = at(r'piano_idle_pick\(pc, cpu, max,')
    cap_at = at(r'piano_iw_max_level\(cur, mode, piano_iw_bursty\(&w->history')
    gate_at = at(r'piano_iw_gate_now\(cdp\)')
    gated_at = at(r'piano_iw_gated_level\(level, mode, gate\)')
    mask_at = at(r'os_atomic_andnot\(&piano_idle_mask, 1u << cpu, release\)')
    ceiling_at = at(r'piano_iw_ceiling\(mach_absolute_time\(\), cdp->cpu_idle_pop != 0 \? cdp->cpu_idle_pop : cdp->rtcPop,')
    dec_at = at(r'ml_set_decrementer\(\(uint32_t\)ceiling\)')
    push_at = at(r'piano_iw_history_push\(&w->history, back - idle_from, pc->residency_abs\[1\]\)')
    outcome_at = at(r'piano_iw_ceiling_outcome\(ceiling, back - slept_from, ceiling != 0 && piano_iw_work_waiting\(cdp\)\)')
    need(do_at >= 0, 'piano_cpuidle_enter no longer calls piano_idle_do for the idle loop')
    need(0 <= cap_at < pick_at, 'the burst hysteresis does not cap the level before the state choice')
    need(0 <= pick_at < gate_at < gated_at < do_at, 'the gate is not read after the state choice and before the CPU_SUSPEND')
    need(gated_at < mask_at < do_at, 'a gated entry does not give back its idle-mask bit before idling')
    need(re.search(r'w->gated\[gate\]\+\+;\s*\n\s*level = 0;', body) is not None, 'a gated entry does not become a WFI (level 0)')
    need(gated_at < ceiling_at < dec_at < do_at, 'the ceiling is not armed from the timer that fires now before the CPU_SUSPEND')
    need(re.search(r'if \(ceiling != 0\) \{', body) is not None and body.count('ml_set_decrementer') == 1,
         'the decrementer is written other than once, under the ceiling')
    need('(mode & PIANO_IDLEWAKE_CEILING) != 0' in body and '(mode & PIANO_IDLEWAKE_GATE) != 0' in body,
         'the gate or the ceiling ignores its mode bit')
    need(do_at < outcome_at and do_at < push_at, 'the ceiling outcome or the history is not taken after the idle')
    need('w->ceiling_rescued++;' in body and 'w->ceiling_expired++;' in body and 'w->ceiling_armed++;' in body,
         'the ceiling counters are missing')

    gate = '\n'.join(function_body(pm, 'piano_iw_gate_now'))
    need('current_processor()->state != PROCESSOR_IDLE' in gate, 'the gate does not read the processor state')
    need('os_atomic_load(&cdp->cpu_signal, relaxed)' in gate and 'SIGPdisabled' in gate, 'the gate does not read cpu_signal')
    need('__builtin_arm_rsr64("ISR_EL1")' in gate, 'the gate does not read ISR_EL1')
    need('os_atomic_thread_fence(acquire)' in gate, 'the gate reads without an acquire fence')
    waiting = '\n'.join(function_body(pm, 'piano_iw_work_waiting'))
    need('PROCESSOR_IDLE' in waiting and '~(uint32_t)SIGPdisabled' in waiting, 'the rescue test does not look at dispatch and signals')
    need(not re.search(r'S3_0_C12_C1[12]|ICC_[A-Z0-9]+_EL1', added), 'the new code reads or writes an ICC register')

    do = function_body(pm, 'piano_idle_do')   # in the patch's context only if a hunk reaches it
    need(not any(line in pm_added for line in do[1:-1]), 'piano_idle_do (the s2idle park path) changed')
    need('PSCI_CPU_SUSPEND64' not in added and 'piano_pm_call(' not in added, 'the new code makes a PSCI call of its own')
    need(not any('piano_idle_do' in line for line in removed), 'a call of piano_idle_do was removed')

    for arg in ('piano-cpuidle-wake', 'piano-cpuidle-ceiling-ms', 'piano-cpuidle-burst'):
        need(f'PE_parse_boot_argn("{arg}"' in added, f'the boot argument {arg} is not parsed')
    need('static _Atomic uint32_t piano_iw_mode_cur = PIANO_IDLEWAKE_DEFAULT;' in added and
         'static _Atomic uint32_t piano_iw_ceiling_ms_cur = PIANO_IDLEWAKE_CEILING_MS_DEFAULT;' in added and
         'static _Atomic uint32_t piano_iw_burst_cur = PIANO_IDLEWAKE_BURST_DEFAULT;' in added,
         'the defaults are not the policy header\'s')
    need(re.search(r'piano_iw_set_ceiling\(piano_iw_ceiling_ms\(iw_ceiling\) >= 0 \? iw_ceiling : PIANO_IDLEWAKE_CEILING_MS_DEFAULT\)',
                   added) is not None, 'an out-of-range ceiling argument is not refused')
    for setter, check in (('piano_cpuidle_set_wake_mode', 'piano_iw_mode('), ('piano_cpuidle_set_ceiling_ms', 'piano_iw_ceiling_ms('),
                          ('piano_cpuidle_set_burst', 'piano_iw_burst(')):
        fn = '\n'.join(function_body(pm, setter))
        need(check in fn and 'EINVAL' in fn and '!piano_cpuidle_on' in fn, f'{setter} does not validate through the policy')

    _, sysctl_added = file_hunks(text, 'bsd/dev/arm64/sysctl.c')
    sysctl = '\n'.join(sysctl_added)
    for name, kind in (('piano_cpuidle_wake', 'CTLTYPE_INT | CTLFLAG_RW'), ('piano_cpuidle_ceiling_ms', 'CTLTYPE_INT | CTLFLAG_RW'),
                       ('piano_cpuidle_burst', 'CTLTYPE_INT | CTLFLAG_RW'), ('piano_cpuidle_wake_stats', 'CTLTYPE_STRING | CTLFLAG_RD')):
        need(re.search(rf'SYSCTL_PROC\(_machdep, OID_AUTO, {name},\n\s*{re.escape(kind)}', sysctl) is not None,
             f'machdep.{name} is not a {kind} sysctl')
    _, h_added = file_hunks(text, 'osfmk/arm64/piano_pm.h')
    for fn in ('piano_cpuidle_wake_mode', 'piano_cpuidle_set_wake_mode', 'piano_cpuidle_ceiling_ms', 'piano_cpuidle_set_ceiling_ms',
               'piano_cpuidle_burst', 'piano_cpuidle_set_burst', 'piano_cpuidle_wake_format'):
        need(any(f' {fn}(' in line for line in h_added), f'piano_pm.h does not declare {fn}')
        need(len(re.findall(rf'^{fn}\(', '\n'.join(pm), re.M)) == 2, f'{fn} is not defined for both the guest and the stub build')
    if failures:
        raise SystemExit('check-cpuidle-wake-patch: ' + '; '.join(failures))
    print(f'{Path(sys.argv[1]).name}: burst cap before the choice, gate after it and before CPU_SUSPEND (mask bit given back), '
          'ceiling from the live deadline, history after the idle; piano_idle_do untouched; 3 arguments, 4 sysctls, no ICC access')


if __name__ == '__main__':
    main()
