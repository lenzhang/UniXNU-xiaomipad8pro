#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Source checks of k27 0162 (piano-cpuidle's ceiling arms the virtual timer on every CPU_SUSPEND) on the patch's own lines.

pad2's K-0160 hang: a CPU_SUSPEND whose deadline was inside k27 0150's 100 ms ceiling was left on XNU's earlier decrementer arm,
and that arm never woke the retained core. 0162 changes piano_iw_ceiling (osfmk/arm64/piano_cpuidle_wake_policy.h, host-tested by
tooling/k27/piano-pm/test_piano_cpuidle_wake_policy.c, byte-checked over 0150 + 0162) and its one call in piano_cpuidle_enter. This
checks the patch itself:

- it touches exactly piano_cpuidle_wake_policy.h and piano_pm.c (0161's machine_routines.c, commpage.c, vm_resident.c and
  MASTER.arm64.bcm2837 are not touched; nor the idle loop, sysctl.c or piano_pm.h);
- piano_iw_ceiling takes a min tick and returns 0 only for an unconfigured ceiling (no `return 0` for a deadline inside, due or
  absent), and its result is min(ceiling, max(min tick, deadline - now));
- the call in piano_cpuidle_enter passes the live deadline (cpu_idle_pop, else rtcPop), the ceiling and PIANO_IDLEWAKE_MIN_TICKS,
  and nothing else assigns the armed interval; ml_set_decrementer stays the one arm (not added, not removed);
- the arms inside the ceiling are counted (ceiling_inside) and printed in machdep.piano_cpuidle_wake_stats;
- no PSCI call, no ICC register access, no removal of piano_idle_do, the gate or the burst code.

  check-cpuidle-ceiling-patch.py PATCH
"""
import re
import sys
from pathlib import Path

FILES = {'osfmk/arm64/piano_cpuidle_wake_policy.h', 'osfmk/arm64/piano_pm.c'}


def file_lines(text, path):
    """PATH's hunks: (post-image lines: context and added, added lines, removed lines)."""
    post, added, removed, current, inside = [], [], [], None, False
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
            post.append(line[1:])
            if line[:1] == '+':
                added.append(line[1:])
        elif line[:1] == '-':
            removed.append(line[1:])
    return post, added, removed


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

    touched = set(re.findall(r'^\+\+\+ b/(\S+)', text, re.M)) | set(re.findall(r'^diff --git a/\S+ b/(\S+)', text, re.M))
    need(touched == FILES, f'0162 touches {sorted(touched)}, not exactly piano_cpuidle_wake_policy.h and piano_pm.c')
    need('SPDX-License-Identifier: APSL-2.0' in text.split('\n---\n', 1)[0], 'the patch message does not carry APSL-2.0')

    # the policy header: piano_iw_ceiling always arms when a ceiling is configured
    hdr, hdr_added, _ = file_lines(text, 'osfmk/arm64/piano_cpuidle_wake_policy.h')
    ceil = function_body(hdr, 'piano_iw_ceiling')
    body = '\n'.join(ceil)
    need(ceil and ceil[0] == 'piano_iw_ceiling(uint64_t now, uint64_t hw_deadline, uint64_t ceiling, uint64_t min_tick)',
         'piano_iw_ceiling does not take (now, hw_deadline, ceiling, min_tick)')
    need(ceil and ceil[0] in hdr_added, 'piano_iw_ceiling\'s signature is not changed by 0162')
    need(body.count('return 0;') == 1 and re.search(r'if \(ceiling == 0\) \{\n\t\treturn 0;\n\t\}', body) is not None,
         'piano_iw_ceiling returns 0 other than for an unconfigured ceiling (a deadline inside, due or absent left alone)')
    need('hw_deadline == 0 ? ceiling :' in body, 'an absent (zero) deadline is not armed at the ceiling')
    need('hw_deadline > now ? hw_deadline - now : shortest' in body, 'a due or past deadline is not armed at the min tick')
    need('min_tick != 0 ? min_tick : 1u' in body and re.search(r'if \(interval < shortest\) \{\n\t\tinterval = shortest;', body),
         'the min tick (0 taken as 1) is not a floor')
    need('return interval < ceiling ? interval : ceiling;' in body, 'the arm is not bounded by the ceiling')
    need(re.search(r'^#define PIANO_IDLEWAKE_MIN_TICKS\s+1u\b', '\n'.join(hdr_added), re.M) is not None,
         'PIANO_IDLEWAKE_MIN_TICKS is not defined as 1 tick')

    # the kernel code
    pm, pm_added, pm_removed = file_lines(text, 'osfmk/arm64/piano_pm.c')
    added = '\n'.join(pm_added)
    post = '\n'.join(pm)
    call = re.search(r'ceiling = piano_iw_ceiling\(mach_absolute_time\(\), cdp->cpu_idle_pop != 0 \? cdp->cpu_idle_pop : cdp->rtcPop,'
                     r'\s*ceiling_abs, PIANO_IDLEWAKE_MIN_TICKS\);', post)
    if not re.search(r'^\s*ceiling_abs, PIANO_IDLEWAKE_MIN_TICKS\);$', added, re.M):
        call = None
    need(call is not None, 'piano_cpuidle_enter does not arm from the live deadline with the ceiling and PIANO_IDLEWAKE_MIN_TICKS')
    need('const uint64_t ceiling_abs = os_atomic_load(&piano_iw_ceiling_abs, relaxed);' in added,
         'the ceiling is not read once for the arm and the inside count')
    need(len(re.findall(r'\bpiano_iw_ceiling\(', post)) == 1, 'piano_iw_ceiling is called other than once')
    need(len(re.findall(r'(?<![\w>.])ceiling\s*=(?!=)', post)) == 1, 'the armed interval is assigned other than by the call')
    need('ml_set_decrementer' not in added and not any('ml_set_decrementer' in line for line in pm_removed),
         'ml_set_decrementer is added or removed (0150\'s one arm under `if (ceiling != 0)` stays)')
    arm = post.find('ml_set_decrementer((uint32_t)ceiling);')
    need(call is not None and 0 <= post.find('ceiling = piano_iw_ceiling(') < post.find('if (ceiling != 0) {') < arm,
         'the arm does not follow the call under `if (ceiling != 0)`')
    need(re.search(r'if \(ceiling < ceiling_abs\) \{\n\s*w->ceiling_inside\+\+;', added) is not None,
         'the arms inside the ceiling are not counted')
    need('uint64_t ceiling_inside;' in added, 'struct piano_iw_cpu has no ceiling_inside')
    need(re.search(r'"\(inside %llu\) expired %llu rescued %llu"', added) is not None and
         'w->ceiling_armed, w->ceiling_inside, w->ceiling_expired, w->ceiling_rescued' in added,
         'machdep.piano_cpuidle_wake_stats does not print the inside count in its place')
    removed = '\n'.join(pm_removed)
    for keep in ('piano_idle_do', 'piano_iw_gate', 'w->gated[gate]++;', 'level = 0;', 'piano_iw_gated_level', 'piano_iw_max_level',
                 'piano_iw_bursty', 'piano_iw_history_push', 'piano_iw_ceiling_outcome', 'os_atomic_andnot', 'PE_parse_boot_argn'):
        need(keep not in removed, f'0162 removes a line with {keep}')
    need('PSCI_CPU_SUSPEND64' not in added and 'piano_pm_call(' not in added, 'the new code makes a PSCI call')
    need(not re.search(r'S3_0_C12_C1[12]|ICC_[A-Z0-9]+_EL1', added), 'the new code reads or writes an ICC register')
    if failures:
        raise SystemExit('check-cpuidle-ceiling-patch: ' + '; '.join(failures))
    print(f'{Path(sys.argv[1]).name}: piano_iw_ceiling arms min(ceiling, max(min tick, deadline - now)) on every CPU_SUSPEND '
          '(0 only for no ceiling), one call with the live deadline and PIANO_IDLEWAKE_MIN_TICKS, 0150\'s one arm kept, inside '
          'counted; only the policy header and piano_pm.c')


if __name__ == '__main__':
    main()
