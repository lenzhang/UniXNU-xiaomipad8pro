#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host test of k27 0150 (piano-cpuidle's CPU_SUSPEND wake guard: gate, ceiling, burst hysteresis) and k27 0162 (the ceiling arms
the virtual timer on every CPU_SUSPEND: min(ceiling, max(1 tick, deadline - now)), the pad2 K-0160 hang), with their mutants.

1. tooling/k27/piano-pm/test_piano_cpuidle_wake_policy.c against the policy header, optimized and under ASan/UBSan;
2. the header is the one patches/k27/0150 adds and 0162 changes, byte for byte (check-policy-header.py);
3. the patches' kernel code uses it where it matters (check-cpuidle-wake-patch.py on 0150, check-cpuidle-ceiling-patch.py on 0162);
4. mutants: each broken copy of the header must fail the C test, each broken copy of a patch must fail its source check.

  python3 tooling/k27/test-piano-cpuidle-wake.py [--no-mutants]
"""
import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
SRC = REPO / 'tooling/k27/piano-pm'
HEADER = 'piano_cpuidle_wake_policy.h'
TEST = 'test_piano_cpuidle_wake_policy.c'
PATCH = next((REPO / 'patches/k27').glob('0150-*.patch'))
PATCH_0162 = next((REPO / 'patches/k27').glob('0162-*.patch'))
CC = os.environ.get('CC', 'cc')
SAN = ['-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']

# (name, old, new): one textual change of the policy header; the C test must fail on each
HEADER_MUTANTS = (
    ('gate ignores a dispatched processor', '\tif (not_idle) {\n\t\treturn PIANO_IW_DISPATCH;', '\tif (0) {\n\t\treturn PIANO_IW_DISPATCH;'),
    ('gate counts SIGPdisabled as work', '(signal & ~sigp_disabled) != 0', 'signal != 0'),
    ('gate ignores posted signals', '(signal & ~sigp_disabled) != 0', '0'),
    ('gate ignores ISR_EL1.I', '(isr & (PIANO_IW_ISR_IRQ | PIANO_IW_ISR_FIQ)) != 0', '(isr & PIANO_IW_ISR_FIQ) != 0'),
    ('gate takes SError as a wake', '(isr & (PIANO_IW_ISR_IRQ | PIANO_IW_ISR_FIQ)) != 0', '(isr & 0x1c0u) != 0'),
    # k27 0162: the ceiling arms every CPU_SUSPEND (the K-0160 hang: a deadline inside the ceiling left on XNU's earlier arm)
    ('0162: ceiling returns 0 for a deadline inside it (the K-0160 hole)', '\tif (ceiling == 0) {\n\t\treturn 0;',
     '\tif (ceiling == 0 || (hw_deadline > now && hw_deadline - now < ceiling)) {\n\t\treturn 0;'),
    ('0162: back to 0150 (inside, due and zero left alone)', '\tif (ceiling == 0) {\n\t\treturn 0;',
     '\tif (ceiling == 0 || hw_deadline <= now || hw_deadline - now <= ceiling) {\n\t\treturn 0;'),
    ('0162: a due or past deadline left alone', '\tif (ceiling == 0) {\n\t\treturn 0;',
     '\tif (ceiling == 0 || (hw_deadline != 0 && hw_deadline <= now)) {\n\t\treturn 0;'),
    ('0162: a zero deadline left alone', 'hw_deadline == 0 ? ceiling :', 'hw_deadline == 0 ? 0 :'),
    ('0162: a zero deadline armed at the min tick', 'hw_deadline == 0 ? ceiling :', 'hw_deadline == 0 ? shortest :'),
    ('0162: a far deadline armed at itself', 'return interval < ceiling ? interval : ceiling;', 'return interval;'),
    ('0162: always the full ceiling', 'return interval < ceiling ? interval : ceiling;', 'return ceiling;'),
    ('0162: arm off by one inside', 'return interval < ceiling ? interval : ceiling;', 'return interval < ceiling ? interval + 1 : ceiling;'),
    ('0162: min tick ignored', 'const uint64_t shortest = min_tick != 0 ? min_tick : 1u;', 'const uint64_t shortest = min_tick != 0 ? 1u : 1u;'),
    ('0162: zero min tick arms zero', 'const uint64_t shortest = min_tick != 0 ? min_tick : 1u;', 'const uint64_t shortest = min_tick;'),
    ('0162: min tick not a floor', '\tif (interval < shortest) {\n\t\tinterval = shortest;', '\tif (0) {\n\t\tinterval = shortest;'),
    ('0162: due deadline wraps', 'hw_deadline > now ? hw_deadline - now : shortest', 'hw_deadline - now'),
    ('0162: min tick constant 0', 'PIANO_IDLEWAKE_MIN_TICKS            1u', 'PIANO_IDLEWAKE_MIN_TICKS            0u'),
    ('0162: min tick constant a decrementer min', 'PIANO_IDLEWAKE_MIN_TICKS            1u', 'PIANO_IDLEWAKE_MIN_TICKS            10u'),
    ('ceiling max over a guard tick', 'CEILING_MS_MAX       5000u', 'CEILING_MS_MAX       20000u'),
    ('ceiling default off', 'CEILING_MS_DEFAULT   100u', 'CEILING_MS_DEFAULT   0u'),
    ('ceiling accepts any value', 'requested <= PIANO_IDLEWAKE_CEILING_MS_MAX ?', '1 ?'),
    ('rescue never counted', 'return work_waiting ? PIANO_IW_CEIL_RESCUED : PIANO_IW_CEIL_EXPIRED;', 'return PIANO_IW_CEIL_EXPIRED;'),
    ('outcome off by one', 'if (slept < armed) {', 'if (slept <= armed) {'),
    ('history counts the residency itself as short', 'idle < residency ? 1u : 0u', 'idle <= residency ? 1u : 0u'),
    ('history never forgets', '(uint8_t)(h->short_bits << 1) | (idle < residency', '(uint8_t)(h->short_bits) | (idle < residency'),
    ('bursty threshold 0 always on', 'threshold != 0 && threshold <= PIANO_IDLEWAKE_HISTORY &&', 'threshold <= PIANO_IDLEWAKE_HISTORY &&'),
    ('bursty off by one', 'piano_iw_history_short(h) >= threshold', 'piano_iw_history_short(h) > threshold'),
    ('burst ignores its mode bit', '(mode & PIANO_IDLEWAKE_BURST) != 0 && bursty', 'bursty'),
    ('gated level ignores its mode bit', '(mode & PIANO_IDLEWAKE_GATE) != 0 && gate != PIANO_IW_CLEAR', 'gate != PIANO_IW_CLEAR'),
    ('gated level never gates', 'gate != PIANO_IW_CLEAR && level > 0 ? 0 : level', 'gate == -1 && level > 0 ? 0 : level'),
    ('default without the gate', '#define PIANO_IDLEWAKE_DEFAULT      PIANO_IDLEWAKE_ALL',
     '#define PIANO_IDLEWAKE_DEFAULT      (PIANO_IDLEWAKE_CEILING | PIANO_IDLEWAKE_BURST)'),
    ('mode keeps unknown bits', 'return requested & PIANO_IDLEWAKE_ALL;', 'return requested;'),
)

# (name, old, new): one textual change of 0162; check-cpuidle-ceiling-patch.py must fail on each
PATCH_0162_MUTANTS = (
    ('call without the min tick', '+\t\t\t    ceiling_abs, PIANO_IDLEWAKE_MIN_TICKS);', '+\t\t\t    ceiling_abs, 0);'),
    ('call with the old ceiling read', '+\t\t\t    ceiling_abs, PIANO_IDLEWAKE_MIN_TICKS);',
     '+\t\t\t    os_atomic_load(&piano_iw_ceiling_abs, relaxed), PIANO_IDLEWAKE_MIN_TICKS);'),
    ('the armed interval zeroed after the call', '+\t\t\t    ceiling_abs, PIANO_IDLEWAKE_MIN_TICKS);\n',
     '+\t\t\t    ceiling_abs, PIANO_IDLEWAKE_MIN_TICKS);\n+\t\t\tceiling = 0;\n'),
    ('ceiling from rtcPop only', ' \t\t\tceiling = piano_iw_ceiling(mach_absolute_time(), cdp->cpu_idle_pop != 0 ? cdp->cpu_idle_pop : cdp->rtcPop,',
     ' \t\t\tceiling = piano_iw_ceiling(mach_absolute_time(), cdp->rtcPop,'),
    ('the arm removed', ' \t\t\t\tml_set_decrementer((uint32_t)ceiling);\n', '-\t\t\t\tml_set_decrementer((uint32_t)ceiling);\n'),
    ('a second arm', '+\t\t\t\t\tw->ceiling_inside++;\n', '+\t\t\t\t\tw->ceiling_inside++;\n+\t\t\t\t\tml_set_decrementer(1);\n'),
    ('inside never counted', '+\t\t\t\t\tw->ceiling_inside++;\n', ''),
    ('inside not printed', 'w->ceiling_armed, w->ceiling_inside, w->ceiling_expired', 'w->ceiling_armed, 0ull, w->ceiling_expired'),
    ('header returns 0 inside the ceiling', '+\tif (ceiling == 0) {\n',
     '+\tif (ceiling == 0 || hw_deadline - now <= ceiling) {\n'),
    ('header keeps a second return 0', '+\treturn interval < ceiling ? interval : ceiling;',
     '+\treturn hw_deadline <= now ? 0 : interval < ceiling ? interval : ceiling;'),
    ('header zero deadline left alone', 'hw_deadline == 0 ? ceiling :', 'hw_deadline == 0 ? 0 :'),
    ('header without the min tick', '+piano_iw_ceiling(uint64_t now, uint64_t hw_deadline, uint64_t ceiling, uint64_t min_tick)',
     '+piano_iw_ceiling(uint64_t now, uint64_t hw_deadline, uint64_t ceiling)'),
    ('patch reaches machine_routines.c (0161\'s file)', '\ndiff --git a/osfmk/arm64/piano_pm.c b/osfmk/arm64/piano_pm.c\n',
     '\ndiff --git a/osfmk/arm64/machine_routines.c b/osfmk/arm64/machine_routines.c\n--- a/osfmk/arm64/machine_routines.c\n'
     '+++ b/osfmk/arm64/machine_routines.c\n@@ -1,1 +1,2 @@\n x\n+y\ndiff --git a/osfmk/arm64/piano_pm.c b/osfmk/arm64/piano_pm.c\n'),
    ('patch drops the gate', ' \t\t\tw->gated[gate]++;\n', '-\t\t\tw->gated[gate]++;\n'),
    ('patch without its licence', 'SPDX-License-Identifier: APSL-2.0', 'SPDX-License-Identifier: none'),
)

# (name, old, new): one textual change of 0150's kernel code; check-cpuidle-wake-patch.py must fail on each
PATCH_MUTANTS = (
    ('a CPU_SUSPEND before the gate', "+\tint level = piano_idle_pick(pc, cpu, max, idle_from, cdp->rtcPop, &param);\n",
     "+\tint level = piano_idle_pick(pc, cpu, max, idle_from, cdp->rtcPop, &param);\n+\t(void)piano_idle_do(cdp, pc, level, param, t0, true);\n"),
    ('gated entry keeps its mask bit', '+\t\t\tos_atomic_andnot(&piano_idle_mask, 1u << cpu, release);   /* piano_idle_pick set it for the CPU_SUSPEND */\n',
     ''),
    ('gated entry still suspends', '+\t\t\tw->gated[gate]++;\n+\t\t\tlevel = 0;\n', '+\t\t\tw->gated[gate]++;\n'),
    ('ceiling from rtcPop only', 'cdp->cpu_idle_pop != 0 ? cdp->cpu_idle_pop : cdp->rtcPop,', 'cdp->rtcPop,'),
    ('ceiling never written', '+\t\t\t\tml_set_decrementer((uint32_t)ceiling);\n', ''),
    ('gate without the processor state', 'const bool not_idle = (int)current_processor()->state != PROCESSOR_IDLE;',
     'const bool not_idle = false;'),
    ('gate without ISR_EL1', '__builtin_arm_rsr64("ISR_EL1"));', '0);'),
    ('gate reads HPPIR1', '__builtin_arm_rsr64("ISR_EL1"));', '__builtin_arm_rsr64("ISR_EL1") | __builtin_arm_rsr64("S3_0_C12_C12_2"));'),
    ('burst cap after the choice', '+\tint level = piano_idle_pick(pc, cpu, max, idle_from, cdp->rtcPop, &param);',
     '+\tint level = piano_idle_pick(pc, cpu, cur, idle_from, cdp->rtcPop, &param);'),
    ('history without residency', 'back - idle_from, pc->residency_abs[1])', 'back - idle_from, 0)'),
    ('no ceiling boot argument', 'PE_parse_boot_argn("piano-cpuidle-ceiling-ms"', 'PE_parse_boot_argn("piano-cpuidle-ceiling"'),
    ('burst sysctl read-only', 'SYSCTL_PROC(_machdep, OID_AUTO, piano_cpuidle_burst,\n+    CTLTYPE_INT | CTLFLAG_RW',
     'SYSCTL_PROC(_machdep, OID_AUTO, piano_cpuidle_burst,\n+    CTLTYPE_INT | CTLFLAG_RD'),
    ('setter without validation', '\tif (!piano_cpuidle_on || ms < 0 || piano_iw_ceiling_ms((uint64_t)ms) < 0) {',
     '\tif (!piano_cpuidle_on || ms < 0) {'),
    ('default mode off', 'static _Atomic uint32_t piano_iw_mode_cur = PIANO_IDLEWAKE_DEFAULT;', 'static _Atomic uint32_t piano_iw_mode_cur = 0;'),
)


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def c_test(work, header_text, flags):
    # the test beside the header: its quoted include looks in its own directory first
    (work / HEADER).write_text(header_text)
    (work / TEST).write_text((SRC / TEST).read_text())
    exe = work / ('t_san' if flags is SAN else 't')
    built = run([CC, '-std=c11', '-Wall', '-Wextra', '-Werror', *flags, '-I', str(work), str(work / TEST), '-o', str(exe)])
    if built.returncode != 0:
        return built.returncode, built.stdout + built.stderr
    out = run([str(exe)])
    return out.returncode, out.stdout + out.stderr


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--no-mutants', action='store_true')
    args = parser.parse_args()
    header = (SRC / HEADER).read_text()
    with tempfile.TemporaryDirectory(prefix='cpuidle-wake.') as tmp:
        work = Path(tmp)
        for flags in (['-O2'], SAN):
            rc, out = c_test(work, header, flags)
            print(out.strip().splitlines()[-1] if out.strip() else '(no output)')
            if rc != 0:
                raise SystemExit(f'test_piano_cpuidle_wake_policy failed ({" ".join(flags)}):\n{out}')
        check = run([sys.executable, str(REPO / 'tooling/k27/check-policy-header.py'), f'osfmk/arm64/{HEADER}', str(SRC / HEADER),
                     str(PATCH), str(PATCH_0162)])
        print(check.stdout.strip())
        if check.returncode != 0:
            raise SystemExit(f'check-policy-header failed: {check.stdout}{check.stderr}')
        source = run([sys.executable, '-I', str(REPO / 'tooling/k27/check-cpuidle-wake-patch.py'), str(PATCH)])
        print(source.stdout.strip())
        if source.returncode != 0:
            raise SystemExit(f'check-cpuidle-wake-patch failed: {source.stdout}{source.stderr}')
        ceiling = run([sys.executable, '-I', str(REPO / 'tooling/k27/check-cpuidle-ceiling-patch.py'), str(PATCH_0162)])
        print(ceiling.stdout.strip())
        if ceiling.returncode != 0:
            raise SystemExit(f'check-cpuidle-ceiling-patch failed: {ceiling.stdout}{ceiling.stderr}')
        if args.no_mutants:
            return
        caught = 0
        for name, old, new in HEADER_MUTANTS:
            if header.count(old) != 1:
                raise SystemExit(f'header mutant "{name}": its text is in the header {header.count(old)} times')
            rc, out = c_test(work, header.replace(old, new), ['-O2'])
            if rc == 0:
                raise SystemExit(f'header mutant not caught by the C test: {name}')
            caught += 1
        patch = PATCH.read_text()
        for name, old, new in PATCH_MUTANTS:
            if patch.count(old) != 1:
                raise SystemExit(f'patch mutant "{name}": its text is in the patch {patch.count(old)} times')
            broken = work / 'mutant.patch'
            broken.write_text(patch.replace(old, new))
            out = run([sys.executable, '-I', str(REPO / 'tooling/k27/check-cpuidle-wake-patch.py'), str(broken)])
            if out.returncode == 0:
                raise SystemExit(f'patch mutant not caught by the source check: {name}')
            caught += 1
        patch = PATCH_0162.read_text()
        for name, old, new in PATCH_0162_MUTANTS:
            if patch.count(old) != 1:
                raise SystemExit(f'0162 patch mutant "{name}": its text is in the patch {patch.count(old)} times')
            broken = work / 'mutant-0162.patch'
            broken.write_text(patch.replace(old, new))
            out = run([sys.executable, '-I', str(REPO / 'tooling/k27/check-cpuidle-ceiling-patch.py'), str(broken)])
            if out.returncode == 0:
                raise SystemExit(f'0162 patch mutant not caught by the source check: {name}')
            caught += 1
        total = len(HEADER_MUTANTS) + len(PATCH_MUTANTS) + len(PATCH_0162_MUTANTS)
        print(f'0150 + 0162 mutants: {caught} of {total} caught ({len(HEADER_MUTANTS)} header, {len(PATCH_MUTANTS)} 0150 kernel code, '
              f'{len(PATCH_0162_MUTANTS)} 0162 patch)')


if __name__ == '__main__':
    main()
