#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the deferred 0140 gate. ordered_sleep_host.py exercises the applied code."""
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
    need(added.count('piano_idle_launchd();') == 1 and added.count('piano_idle_gate_arm(&piano_idle_gate,') == 1
         and re.search(r'piano_idle_launchd\(void\)\n\{[^;]+;\s*\}\s*piano_idle_gate_arm\(', added, re.S)
         and 'thread_call_enter_delayed(piano_idle_gate_call' in added, 'missing launchd arm')
    need('piano_idle_gate_check(&piano_idle_gate, now, all_up)' in added
         and 'piano_idle_gate_level(piano_idle_wanted, piano_cpuidle_max, answer, by_sysctl)' in added
         and 'return PIANO_GATE_WARN;' in added and 'if (!piano_idle_gate.decided)' in added,
         'the gate must keep checking after timeout')
    need(added.count('piano_pm_call(PSCI_SET_SUSPEND_MODE,') == 1 and
         re.search(r'if \(answer == PIANO_GATE_RAISE_UP\).*?piano_idle_start_mode\(\);.*?'
                   r'os_atomic_store\(&piano_idle_ready, true, release\)', added, re.S),
         'defer the single mode call until ready and publish only after return')
    need('in force after SMP bring-up' in added, 'the console line is missing')
    need(re.search(r'piano_idle_wanted = level;\s+os_atomic_store\(&piano_cpuidle_by_sysctl, true, relaxed\);'
                   r'\s+const bool ready = os_atomic_load\(&piano_idle_ready, relaxed\);'
                   r'\s+if \(ready\) \{\s+os_atomic_store\(&piano_cpuidle_cur, level, relaxed\);', added),
         'the setter must remember a pending value without bypassing readiness')
    need('PROCESSOR_IDLE' in added and 'InitState | StartedState' in added and 'SIGPdisabled' in added,
         'the every-CPU-up test lacks a condition (processor state, Init and Started flags, SIGPdisabled)')
    # no boot argument, no switch
    need('PE_parse_boot_argn' not in added, '0140 adds a boot argument')
    need('SYSCTL' not in added, '0140 adds a sysctl')
    need(set(re.findall(r'^\+\+\+ b/(\S+)', text, re.M)) == {
        'osfmk/vm/vm_resident.c', 'osfmk/arm64/piano_pm.c', 'osfmk/arm64/piano_cpuidle_gate_policy.h'},
         'unexpected 0140 integration paths')
    if failures:
        raise SystemExit('check-cpuidle-gate-patch: ' + '; '.join(failures))
    print(f'{Path(sys.argv[1]).name}: piano_pm.c uses the gate (initial level 0, one-shot call, policy raise, sysctl mark; no argument, no switch)')


if __name__ == '__main__':
    main()
