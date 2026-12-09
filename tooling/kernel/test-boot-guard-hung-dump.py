#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""k27 0141: the boot guard dumps what every CPU was doing before it resets for a hung CPU.

Host checks of the patch itself (patches/k27/0141-*.patch):
  - it is in the kernel's patch plan, with its README row;
  - the header it adds (osfmk/arm64/piano_guard_dump.h) is compiled by the host's cc as it is in the patch: the record layout
    (64 bytes, offsets), every line of the dump (printf strings), the ages, DAIF, the tag characters;
  - the dump runs after the guard's existing "took no interrupt" line and BEFORE the delay and the PSCI reset;
  - no new boot argument, no new cross-CPU call (xcall / cpu_signal / PSCI) and no write to the SPMI word;
  - the lines go through printf, which console_write mirrors into the pstore RAM mailbox (patch 0055);
  - one CPU is three lines (the kernel's counts, its last IPI, the GIC CPU interface with the idle entry), each naming the CPU and
    its role again and each under PIANO_HB_CPU_LINE (200) characters at the widest field values: the kernel's printf keeps the
    first 255 characters of one line (console_printbuf_putc), and the one-line form lost every CPU's pmr/rpr/igrpen1 and idle record.
PIANO_XNU_TREE (a Git checkout of the XNU source with the k27 series through 0140 applied, never modified) adds a
`git apply --check` of the patch on it.
"""

import importlib
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
driver = importlib.import_module('build-kernel')
source = driver.source
REPO = source.REPO
K27 = REPO / 'patches/k27'
HEADER = 'osfmk/arm64/piano_guard_dump.h'


def the_patch():
    found = sorted(K27.glob('0141-*.patch'))
    assert len(found) == 1, found
    return found[0]


def files_of(text):
    """{path: the patch lines of that file's diff}"""
    out, path = {}, None
    for line in text.split('\n'):
        match = re.match(r'diff --git a/(\S+) b/\S+$', line)
        if match:
            path = match.group(1)
            out[path] = []
        elif path is not None:
            out[path].append(line)
    return out


def added(lines):
    return [line[1:] for line in lines if line.startswith('+') and not line.startswith('+++')]


class Patch(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.path = the_patch()
        cls.text = cls.path.read_text()
        cls.files = files_of(cls.text)
        cls.header = '\n'.join(added(cls.files[HEADER])) + '\n'

    def test_it_has_a_readme_row_and_is_in_the_plan(self):
        self.assertEqual(self.path.name[:4], '0141')
        readme = (K27 / 'README.md').read_text()
        self.assertIn(f'| [0141]({self.path.name}) |', readme)
        plan = [entry['path'] for entry in source.patch_plan(None, 'k273', 'native-wc-options', 66)]
        self.assertIn(f'k27/{self.path.name}', plan)
        self.assertGreater(plan.index(f'k27/{self.path.name}'), plan.index('k27/0140-k27-piano-cpuidle-psci-states-only-after-smp-bring-up.patch'))

    def test_it_touches_only_the_files_it_needs(self):
        self.assertEqual(sorted(self.files), sorted([
            'osfmk/arm/cpu_common.c', 'osfmk/arm64/cpu.c', 'osfmk/arm64/machine_routines.c', HEADER,
            'osfmk/arm64/piano_pm.c', 'osfmk/arm64/piano_pm.h']))
        self.assertTrue(self.text.startswith('From 0000000000000000000000000000000000000000 '))

    def test_the_dump_runs_after_the_existing_line_and_before_the_delay_and_the_psci_reset(self):
        body = self.files['osfmk/arm64/machine_routines.c']
        start = next(i for i, line in enumerate(body) if 'piano_guard_dump(stuck, now / NSEC_PER_MSEC);' in line)
        window = [line[1:] for line in body[start - 4:start + 6]]
        joined = '\n'.join(window)
        self.assertLess(joined.index('took no interrupt across'), joined.index('piano_guard_dump(stuck'))
        self.assertLess(joined.index('piano_guard_dump(stuck'), joined.index('delay(200000);'))
        self.assertLess(joined.index('delay(200000);'), joined.index('piano_psci_reset(PR_GUARD_CPU);'))
        # the call is added, the line before it and the delay are context: the guard's course is the one before
        self.assertTrue(body[start].startswith('+'))
        self.assertTrue(any(line.startswith(' ') and 'took no interrupt' in line or 'PIANO_GUARD_QUIET_TICKS, into' in line
                            for line in body[start - 3:start]))
        removed = [line for line in '\n'.join('\n'.join(v) for v in self.files.values()).split('\n')
                   if line.startswith('-') and not line.startswith('---')]
        self.assertEqual(removed, [], 'diagnostic only: the patch removes no line')

    def test_the_dump_is_one_block_printed_with_printf(self):
        text = '\n'.join(added(self.files['osfmk/arm64/machine_routines.c']))
        self.assertIn('printf("%s\\n", line);', text)                       # every line through printf
        self.assertIn('printf("piano-boot-guard: dump: end (the lines are in the pstore mailbox too)\\n");', text)
        order = [text.index(token) for token in (
            'piano_hb_format_head(', 'piano_hb_format_cpu(', 'piano_hb_format_cpu_sgi(', 'piano_hb_format_cpu_idle(',
            'piano_hb_format_gate(', 'piano_hb_format_ipi(', 'piano_hb_format_spmi(', 'dump: end')]
        self.assertEqual(order, sorted(order))
        # one CPU is three lines, each formatted into the buffer and printed at once, in the loop's body
        for name in ('piano_hb_format_cpu', 'piano_hb_format_cpu_sgi', 'piano_hb_format_cpu_idle'):
            self.assertEqual(text.count(f'\t\t{name}(line, sizeof(line), &v);\n\t\tpiano_hb_line(line);\n'), 1, name)
        # the pstore mirror sits in console_write, ahead of any serial output: a printf lands in the RAM mailbox at once
        pstore = sorted(K27.glob('0055-*.patch'))[0].read_text()
        self.assertRegex(pstore, r'\+console_write\(char \*str, int size\)\n\+?\{?\s*\n?.*console_pstore_put\(str, size\)|'
                         r'console_pstore_put\(str, size\);')

    def test_no_new_boot_argument_no_cross_cpu_call_and_the_spmi_word_is_only_read(self):
        everything = '\n'.join('\n'.join(added(lines)) for lines in self.files.values())
        self.assertNotRegex(everything, r'PE_parse_boot_arg')
        self.assertNotRegex(everything, r'cpu_xcall|cpu_broadcast_xcall|cpu_immediate_xcall|cpu_signal\(|PE_cpu_signal|signalCPU|ml_cpu_signal')
        self.assertNotRegex(everything, r'piano_pm_call|psci_|smc|hvc')
        self.assertNotRegex(everything, r'piano_spmi_take|halt_bus_take|compare_exchange|os_atomic_cmpxchg|piano_spmi_words\.\w+\s*=[^=]')
        # the only switch is the guard's own CPU check
        self.assertIn('piano_hb_on = piano_guard_cpus;', everything)
        self.assertEqual(len(re.findall(r'piano_spmi_words\.\w+', everything)), len(re.findall(r'os_atomic_load\(&piano_spmi_words\.\w+', everything)))

    def test_the_kernel_formats_into_a_buffer_the_widest_line_fits(self):
        text = '\n'.join(added(self.files['osfmk/arm64/machine_routines.c']))
        self.assertIn('\tchar line[640];', text)

    def per_cpu_formats(self):
        """the format strings of the header that start a per-CPU line, in the header's order"""
        out = []
        for call in re.findall(r'snprintf\(buf, len,((?:\s*"(?:[^"\\]|\\.)*")+),', self.header):
            text = ''.join(re.findall(r'"((?:[^"\\]|\\.)*)"', call))
            if text.startswith('piano-boot-guard: dump: cpu %d %s: '):
                out.append(text)
        return out

    def test_one_cpu_is_three_lines_and_no_line_carries_the_whole_record(self):
        # the one-line form ran past the 255 characters the kernel's printf keeps of one line on a hung boot (383 with that
        # CPU's captured values)
        lines = self.per_cpu_formats()
        self.assertEqual(len(lines), 3)
        words = ('proc-state', 'last sgi #', 'idle %s level')   # the counts, the last IPI, the GIC state with the idle entry
        for text, word in zip(lines, words):
            self.assertEqual([w for w in words if w in text], [word])
        self.assertIn('#define PIANO_HB_CPU_LINE 200', self.header)

    def test_each_cpu_writes_only_its_own_record(self):
        text = '\n'.join(added(self.files['osfmk/arm64/machine_routines.c']))
        for name in ('piano_hb_sgi', 'piano_hb_idle_enter', 'piano_hb_idle_state', 'piano_hb_idle_exit'):
            body = text[text.index(f'\n{name}(') :].split('\n}\n', 1)[0]
            self.assertIn('&piano_hb[cdp->cpu_number]', body, name)
            self.assertNotRegex(body, r'piano_hb\[(?!cdp->cpu_number)', name)

    def test_the_hooks_sit_in_the_ipi_handler_and_the_idle_paths(self):
        self.assertIn('piano_hb_sgi(cpu_data_ptr);', '\n'.join(added(self.files['osfmk/arm/cpu_common.c'])))
        cpu = '\n'.join(added(self.files['osfmk/arm64/cpu.c']))
        self.assertIn('piano_hb_idle_enter(cpu_data_ptr);', cpu)
        self.assertIn('piano_hb_idle_exit(cpu_data_ptr);', cpu)
        pm = '\n'.join(added(self.files['osfmk/arm64/piano_pm.c']))
        self.assertEqual(pm.count('piano_hb_idle_state('), 2)           # the CPU_SUSPEND branch and the WFI branch
        self.assertIn('piano_hb_idle_exit(cdp);', pm)                    # the power-down resume
        self.assertIn('piano_cpuidle_gate_view(', pm)

    @unittest.skipUnless(os.environ.get('PIANO_XNU_TREE'), 'PIANO_XNU_TREE: a checkout of the XNU source with the k27 series through 0140')
    def test_the_patch_applies_to_the_series_through_0140(self):
        tree = Path(os.environ['PIANO_XNU_TREE']).resolve(strict=True)
        subprocess.run([*source.GIT, '-C', str(tree), 'apply', '--check', str(self.path)], env=source.GIT_ENV, check=True)


# The fixture links the added header as it is in the patch: lines, ages and layout.
FIXTURE = r'''
#include <stdio.h>
#include <string.h>
#include <stddef.h>
#include "piano_guard_dump.h"

static int fails;
#define EXPECT(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); fails++; } } while (0)
#define SAME(got, want) do { if (strcmp((got), (want)) != 0) { printf("FAIL line %d:\n  got  %s\n  want %s\n", __LINE__, (got), (want)); fails++; } } while (0)

/* The three lines of one CPU each name it with its role, so a reader pairs them. */
static int all_three_name(const struct piano_hb_cpu_view *v, const char *role)
{
	char a[PIANO_HB_CPU_LINE], b[PIANO_HB_CPU_LINE], c[PIANO_HB_CPU_LINE], want[24];
	snprintf(want, sizeof(want), "cpu %d %s:", v->cpu, role);
	piano_hb_format_cpu(a, sizeof(a), v); piano_hb_format_cpu_sgi(b, sizeof(b), v); piano_hb_format_cpu_idle(c, sizeof(c), v);
	return strstr(a, want) && strstr(b, want) && strstr(c, want) ? 0 : 1;
}

int main(void)
{
	char line[640];
	EXPECT(sizeof(struct piano_hb) == 64);
	EXPECT(offsetof(struct piano_hb, sgi_at) == 0);
	EXPECT(offsetof(struct piano_hb, sgi_pc) == 8);
	EXPECT(offsetof(struct piano_hb, sgi_thread) == 16);
	EXPECT(offsetof(struct piano_hb, idle_at) == 24);
	EXPECT(offsetof(struct piano_hb, exit_at) == 32);
	EXPECT(offsetof(struct piano_hb, sgi_cpsr) == 40);
	EXPECT(offsetof(struct piano_hb, sgi_count) == 44);
	EXPECT(offsetof(struct piano_hb, idle_entries) == 48);
	EXPECT(offsetof(struct piano_hb, idle_param) == 52);
	EXPECT(offsetof(struct piano_hb, idle_level) == 56);
	EXPECT(offsetof(struct piano_hb, in_idle) == 57);
	EXPECT(offsetof(struct piano_hb, sgi_pmr) == 58);
	EXPECT(offsetof(struct piano_hb, sgi_rpr) == 59);
	EXPECT(offsetof(struct piano_hb, sgi_igrpen1) == 60);
	EXPECT(offsetof(struct piano_hb, flags) == 61);

	piano_hb_format_head(line, sizeof(line), 5, 2, 30312, 0x1a2b4000, 8);
	SAME(line, "piano-boot-guard: dump: CPU 5 hung (no interrupt across 2 ticks), uptime 30312 ms, 8 CPUs, kernel slide 0x1a2b4000 (pc - slide = the unslid address)");

	struct piano_hb_cpu_view v;
	memset(&v, 0, sizeof(v));
	v.cpu = 5; v.hung = true; v.up = true; v.proc_state = 4; v.cpu_flags = 0x3000; v.cpu_signal = 0;
	v.irq_ex = 1234; v.quiet_ticks = 2; v.ipi_cnt = 3; v.nops_sent = 2; v.armcpu_sgi = 3; v.armcpu_timer = 9000;
	v.hb.sgi_at = 1; v.hb.sgi_pc = 0xfffffff0071234a8ULL; v.hb.sgi_thread = 0xfffffe2a1b0c3000ULL; v.hb.sgi_cpsr = 0x604003c5;
	v.hb.sgi_count = 3; v.hb.sgi_pmr = 0xf8; v.hb.sgi_rpr = 0x80; v.hb.sgi_igrpen1 = 1; v.hb.flags = PIANO_HB_FLAG_IDLE_THREAD;
	v.hb.idle_level = 1; v.hb.idle_param = 0x40000001; v.hb.in_idle = 1; v.hb.idle_entries = 812;
	v.sgi_age_ms = 20102; v.idle_age_ms = 20099; v.exit_age_ms = 20103;
	piano_hb_format_cpu(line, sizeof(line), &v);
	SAME(line, "piano-boot-guard: dump: cpu 5 HUNG: proc-state 4 flags 0x3000 sigp 0x0 irq_ex 1234 quiet 2 ticks ipi_cnt 3 nops_sent 2 "
	    "armcpu sgi 3 timer 9000");
	piano_hb_format_cpu_sgi(line, sizeof(line), &v);
	SAME(line, "piano-boot-guard: dump: cpu 5 HUNG: last sgi #3 20102 ms ago pc 0xfffffff0071234a8 cpsr 0x604003c5 daif DAIF mode 0x5 "
	    "thread 0xfffffe2a1b0c3000 (idle thread)");
	piano_hb_format_cpu_idle(line, sizeof(line), &v);
	SAME(line, "piano-boot-guard: dump: cpu 5 HUNG: pmr 0xf8 rpr 0x80 igrpen1 1 | idle IN level 1 psci 0x40000001 "
	    "entry 20099 ms ago exit 20103 ms ago entries 812");

	/* a CPU that never took an IPI and never idled, not up, no saved state; the others' roles */
	memset(&v, 0, sizeof(v));
	v.cpu = 2; v.up = false; v.proc_state = 0; v.sgi_age_ms = v.idle_age_ms = v.exit_age_ms = PIANO_HB_NEVER;
	v.hb.flags = PIANO_HB_FLAG_NO_STATE | PIANO_HB_FLAG_IDLE_PD;
	piano_hb_format_cpu(line, sizeof(line), &v);
	SAME(line, "piano-boot-guard: dump: cpu 2 not up: proc-state 0 flags 0x0 sigp 0x0 irq_ex 0 quiet 0 ticks ipi_cnt 0 nops_sent 0 "
	    "armcpu sgi 0 timer 0");
	piano_hb_format_cpu_sgi(line, sizeof(line), &v);
	SAME(line, "piano-boot-guard: dump: cpu 2 not up: last sgi #0 never ago pc 0x0 cpsr 0x00000000 daif .... mode 0x0 thread 0x0");
	piano_hb_format_cpu_idle(line, sizeof(line), &v);
	SAME(line, "piano-boot-guard: dump: cpu 2 not up: pmr 0x00 rpr 0x00 igrpen1 0 (no saved state) | idle out level 0 psci 0x0 "
	    "power-down entry never ago exit never ago entries 0");
	v.up = true; EXPECT(all_three_name(&v, "up") == 0);
	v.self = true; EXPECT(all_three_name(&v, "self") == 0);
	v.hung = true; EXPECT(all_three_name(&v, "HUNG") == 0);
	/*
	 * The widest field values a dump can print: every count and word at the widest of its type (the quiet ticks are a uint8 in the
	 * kernel's guard, 255 at most), every note set, the ages at 9999999999 ms (115 days of uptime), the CPU as -1 and the longest
	 * role. Each line fits PIANO_HB_CPU_LINE (200) bytes whole: 198, 174 and 196 characters.
	 */
	memset(&v, 0xff, sizeof(v)); v.hung = false; v.quiet_ticks = 255; v.sgi_age_ms = v.idle_age_ms = v.exit_age_ms = 9999999999ULL;
	char a[PIANO_HB_CPU_LINE], b[PIANO_HB_CPU_LINE], c[PIANO_HB_CPU_LINE];
	size_t la = piano_hb_format_cpu(a, sizeof(a), &v), lb = piano_hb_format_cpu_sgi(b, sizeof(b), &v),
	    lc = piano_hb_format_cpu_idle(c, sizeof(c), &v);
	EXPECT(la < sizeof(a) && lb < sizeof(b) && lc < sizeof(c));
	EXPECT(strstr(a, "timer 4294967295") != NULL && strstr(b, "(idle thread)") != NULL && strstr(c, "entries 4294967295") != NULL);
	/* every field at UINT32_MAX / UINT64_MAX, ages no boot reaches: no line comes near the 255 characters the kernel's printf keeps
	 * of one line (console_printbuf_putc), so no value cuts a line: 205, 184 and 216 here */
	v.quiet_ticks = 0xffffffffu; v.sgi_age_ms = v.idle_age_ms = v.exit_age_ms = 18446744073709551614ULL;
	EXPECT(piano_hb_format_cpu(line, sizeof(line), &v) < 255 && piano_hb_format_cpu_sgi(line, sizeof(line), &v) < 255 &&
	    piano_hb_format_cpu_idle(line, sizeof(line), &v) < 255);
	{ char d[5]; piano_hb_daif(0x3c0, d); SAME(d, "DAIF"); piano_hb_daif(0x80, d); SAME(d, "..I."); piano_hb_daif(0x240, d); SAME(d, "D..F"); }

	struct piano_hb_gate_view g = { .idle_on = true, .decided = false, .level = 0, .max = 1, .up_checks = 1, .checks = 29,
	    .armed_ms = 412, .now_ms = 30310 };
	piano_hb_format_gate(line, sizeof(line), &g);
	SAME(line, "piano-boot-guard: dump: gate: level 0 of 1, in force n (the gate is still waiting: WFI only), 29 checks, 1 up in a row, armed at 412 ms, now 30310 ms");
	g.decided = true; g.level = 1; g.up_checks = 2; g.checks = 2; g.now_ms = 30312;
	piano_hb_format_gate(line, sizeof(line), &g);
	SAME(line, "piano-boot-guard: dump: gate: level 1 of 1, in force y (raised after SMP bring-up), 2 checks, 2 up in a row, armed at 412 ms, now 30312 ms");
	g.by_sysctl = true; piano_hb_format_gate(line, sizeof(line), &g);
	EXPECT(strstr(line, ", level set by machdep.piano_cpuidle_level") != NULL);
	g.idle_on = false; piano_hb_format_gate(line, sizeof(line), &g);
	SAME(line, "piano-boot-guard: dump: gate: piano-cpuidle off (WFI only, no gate)");

	piano_hb_format_ipi(line, sizeof(line), 52, 50, 12, 3);
	SAME(line, "piano-boot-guard: dump: ipi_sent 52 ipi_taken 50 (ArmCpu, machdep.armcpu_timer_stats), guard nops sent 12 in 3 ticks");

	struct piano_hb_spmi_view s = { .owner = 0, .takes = 100, .contended = 4, .taken_over = 0, .hold_max_us = 33, .wait_max_us = 1881, .holder_cpu = -1 };
	piano_hb_format_spmi(line, sizeof(line), &s);
	SAME(line, "piano-boot-guard: dump: spmi lock free; takes 100 contended 4 taken_over 0 hold_max 33 us wait_max 1881 us");
	s.owner = 0x48414c54; s.depth = 1; s.holder = 0xfffffe2a1b0c3000ULL; s.holder_cpu = 5; s.prev_valid = true; s.same_hold = true;
	piano_hb_format_spmi(line, sizeof(line), &s);
	SAME(line, "piano-boot-guard: dump: spmi lock held by tag 0x48414c54 \"HALT\" depth 1 thread 0xfffffe2a1b0c3000 (cpu 5), the same hold as at the tick before (held since at least then); takes 100 contended 4 taken_over 0 hold_max 33 us wait_max 1881 us");
	s.holder_cpu = -1; s.same_hold = false; s.owner = 0x01020304;
	piano_hb_format_spmi(line, sizeof(line), &s);
	EXPECT(strstr(line, "tag 0x01020304 \"....\"") != NULL && strstr(line, "(on no CPU now), a different hold than at the tick before") != NULL);
	s.prev_valid = false; piano_hb_format_spmi(line, sizeof(line), &s);
	EXPECT(strstr(line, "no sample from the tick before") != NULL);

	if (fails) { printf("%d failed\n", fails); return 1; }
	printf("ok\n");
	return 0;
}
'''


class HeaderOnTheHost(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        scratch = TemporaryDirectory(prefix='guard-dump-')
        cls.addClassCleanup(scratch.cleanup)
        cls.root = Path(scratch.name)
        patch = the_patch().read_text()
        (cls.root / 'piano_guard_dump.h').write_text('\n'.join(added(files_of(patch)[HEADER])) + '\n')
        (cls.root / 'fixture.c').write_text(FIXTURE)

    def build(self, *extra):
        binary = self.root / 'fixture'
        subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wformat=2', *extra, '-I', str(self.root),
                        str(self.root / 'fixture.c'), '-o', str(binary)], check=True)
        return binary

    def test_the_record_layout_and_every_line_of_the_dump(self):
        result = subprocess.run([str(self.build())], capture_output=True, text=True)
        self.assertEqual((result.returncode, result.stdout.strip().split('\n')[-1]), (0, 'ok'), result.stdout)

    def test_it_builds_clean_with_the_kernels_strictness(self):
        self.build('-Wconversion', '-Wno-sign-conversion', '-Wmissing-prototypes', '-Wshadow', '-Wpointer-arith')

    def test_a_layout_change_fails_the_build(self):
        broken = self.root / 'broken.c'
        header = (self.root / 'piano_guard_dump.h').read_text().replace('uint16_t pad;', 'uint32_t pad;')
        (self.root / 'broken.h').write_text(header)
        broken.write_text('#include <stdio.h>\n#include "broken.h"\nint main(void){return 0;}\n')
        result = subprocess.run(['cc', '-std=gnu11', '-I', str(self.root), str(broken), '-o', str(self.root / 'broken')],
                                capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('one cache line', result.stderr)


if __name__ == '__main__':
    unittest.main()
