#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Source checks of k27 0140 (piano-cpuidle's PSCI states only after the SMP bring-up) on the patch's added kernel lines.

The host test of the gate's decisions is tooling/k27/piano-pm/test_piano_cpuidle_gate_policy.c; this checks that piano_pm.c uses
them: the old init stored the boot argument's level in force at once, the new one stores the gate's initial level and arms the
one-shot call; nothing may add a boot argument or a switch for it.
"""
import re
import sys
from pathlib import Path


def main():
    text = Path(sys.argv[1]).read_text()
    added = '\n'.join(line[1:] for line in text.splitlines() if line.startswith('+') and not line.startswith('+++'))
    removed = '\n'.join(line[1:] for line in text.splitlines() if line.startswith('-') and not line.startswith('---'))
    failures = []

    def need(cond, what):
        if not cond:
            failures.append(what)

    need('os_atomic_store(&piano_cpuidle_cur, (int)level, relaxed);' in removed,
         'the old init (the argument\'s level in force at once) is not removed')
    need('os_atomic_store(&piano_cpuidle_cur, piano_idle_gate_initial_level((int)level), relaxed);' in added,
         'init does not store the gate\'s initial level')
    need(not re.search(r'os_atomic_store\(&piano_cpuidle_cur, \(int\)level', added), 'init still stores the argument\'s level')
    need('piano_idle_gate_arm(&piano_idle_gate' in added and 'thread_call_enter_delayed(piano_idle_gate_call' in added,
         'init does not arm the one-shot thread call')
    need(re.search(r'piano_idle_gate_check\(&piano_idle_gate, now, all_up\)', added), 'the tick does not use the policy check')
    need('piano_idle_gate_level(old, piano_cpuidle_max, answer, by_sysctl)' in added, 'the raise does not go through the policy')
    need('in force after SMP bring-up' in added, 'the console line is missing')
    # the setter's own store of the level is context: the mark must come in the hunk right before it
    need(re.search(r'^ ?\+?\s*os_atomic_store\(&piano_cpuidle_by_sysctl, true, relaxed\);[^\n]*\n[^\n]*os_atomic_store\(&piano_cpuidle_cur, level, relaxed\);',
                   '\n'.join(l[1:] for l in text.splitlines() if l[:1] in ' +'), re.M) is not None,
         'the sysctl setter does not mark its level before storing it')
    need('PROCESSOR_IDLE' in added and 'InitState | StartedState' in added and 'SIGPdisabled' in added,
         'the every-CPU-up test lacks a condition (processor state, Init and Started flags, SIGPdisabled)')
    # no boot argument, no switch
    need('PE_parse_boot_argn' not in added, '0140 adds a boot argument')
    need('SYSCTL' not in added, '0140 adds a sysctl')
    need(set(re.findall(r'^\+\+\+ b/(\S+)', text, re.M)) == {'osfmk/arm64/piano_pm.c', 'osfmk/arm64/piano_cpuidle_gate_policy.h'},
         '0140 touches other files than piano_pm.c and its policy header')
    if failures:
        raise SystemExit('check-cpuidle-gate-patch: ' + '; '.join(failures))
    print(f'{Path(sys.argv[1]).name}: piano_pm.c uses the gate (initial level 0, one-shot call, policy raise, sysctl mark; no argument, no switch)')


if __name__ == '__main__':
    main()
