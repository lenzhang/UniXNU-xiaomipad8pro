#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the native ArmCpu patch plan with the pinned source and kernel recipes.

Set ARMCPU_SOURCE to a local ArmCpu Git mirror and K27_RECIPE_DIR to native
kernel compiler recipes. ARMCPU_PORT_REPO selects a different Piano revision.
"""
import importlib
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest

REPO = Path(os.environ.get('ARMCPU_PORT_REPO', Path(__file__).resolve().parents[2])).resolve()
sys.path.insert(0, str(REPO / 'tooling/kernel'))
driver = importlib.import_module('build-kernel')


class ArmCpuHostTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        scratch = TemporaryDirectory(prefix='armcpu-host-')
        cls.addClassCleanup(scratch.cleanup)
        cls.root = Path(scratch.name)
        pins = driver.inputs.source_pins()
        mirror = cls.root / 'mirror'
        mirror.mkdir()
        (mirror / 'ArmCpu').symlink_to(Path(os.environ['ARMCPU_SOURCE']).resolve())
        cls.checkout = cls.root / 'ArmCpu'
        driver.materialize_pin(cls.checkout, 'ArmCpu', pins, mirror)
        for entry in driver.source.patch_plan(None, 'k273', 'native-options', 66):
            if entry['path'].startswith('armcpu/'):
                patch = driver.source.verified_patch(entry, None, None)
                subprocess.run([*driver.source.GIT, '-C', cls.checkout, 'apply', '--index', '-'],
                               input=patch, env=driver.source.GIT_ENV, check=True)
        cls.text = (cls.checkout / 'ArmCpu.cpp').read_text()

    def test_darwin_instruction_order(self):
        obj = self.root / 'asm-objects'
        subprocess.run([sys.executable, REPO / 'tooling/k27/build-native-kext.py',
                        'ArmCpu', self.checkout / 'ArmCpu.cpp', '--out', obj], check=True)
        assembly = subprocess.check_output(['xcrun', 'otool', '-tv', obj / 'ArmCpu.o'], text=True).lower()
        instructions = '\n'.join(re.sub(r'^\s*[0-9a-f]+\s+', '', line).replace('\t', ' ')
                                 for line in assembly.splitlines())
        self.assertRegex(instructions, r'isb\nmrs x[0-9]+, cntvct_el0')
        self.assertRegex(instructions, r'msr icc_igrpen1_el1, x[0-9]+\ndsb sy\nisb')
        self.assertRegex(instructions, r'dsb ishst\nmsr icc_sgi1r_el1, x[0-9]+\nisb')
        self.assertRegex(instructions, r'msr cntv_ctl_el0, x[0-9]+\nisb')
        self.assertNotRegex(self.text, r'__asm__ volatile \("[^"]*;')
        self.assertIn(r'msr icc_sgi1r_el1, %1\n\tisb\n\tmrs %0, cntvct_el0', self.text)


    def test_idle_latency_registration(self):
        self.assertEqual(self.text.count('info.powergate_latency = gIdleLatencyNs;'), 2)
        self.assertEqual(self.text.count('setProperty ("ArmCpuIdleLatencyUS",'), 2)
        registration = self.text.index('PE_parse_boot_argn ("armcpu-idle-latency-us"')
        self.assertLess(registration, self.text.index('!prepareGic ()', registration))
        policy = re.search(r'static constexpr uint32_t idleLatencyNs .*?^}', self.text,
                           re.MULTILINE | re.DOTALL).group()
        fixture = self.root / 'latency.cpp'
        fixture.write_text('#include <cstdint>\n' + policy + """
static_assert(idleLatencyNs(0) == 0);
static_assert(idleLatencyNs(1) == 1000);
static_assert(idleLatencyNs(129) == 129000);
static_assert(idleLatencyNs(130) == 130000);
static_assert(idleLatencyNs(5000) == 5000000);
static_assert(idleLatencyNs(5001) == 0);
static_assert(idleLatencyNs(UINT64_MAX) == 0);
""")
        subprocess.run(['c++', '-std=c++20', '-Wall', '-Wextra', '-Werror', '-fsyntax-only', fixture],
                       check=True)
        paths = [entry['path'] for entry in driver.source.patch_plan(None, 'k273', 'native', 66)]
        native = 'k27/0102-k27-armcpu-idle-latency.patch'
        self.assertIn(native, paths)
        patch = (REPO / 'patches' / native).read_text()
        self.assertIn('if (idle_wfe_poll || cpu_data_ptr->cpu_idle_latency != 0)', patch)
        self.assertIn('&virt_idle_exit[2]', patch)


    def test_timer_priority_affects_only_the_virtual_ppi(self):
        self.assertIn('gRaiseTimerPriority = timerPriority == 1;', self.text)
        self.assertIn('write32 (sgi, offset, redistributorPriority (offset, gRaiseTimerPriority))',
                      self.text)
        self.assertIn('read32 (redist + 0x10000, kTimerPriorityWord)', self.text)
        self.assertIn('if ((id & 0xffffff) == 27)', self.text)
        policy = re.search(r'static constexpr uint32_t kVirtualTimerIntid .*?^}\n',
                           self.text, re.MULTILINE | re.DOTALL).group()
        fixture = self.root / 'priority.cpp'
        fixture.write_text('#include <cstdint>\n' + policy + """
static_assert(kVirtualTimerIntid == 16 + 11);
static_assert(kSgiPpiEnable == 0x0800ffff);
static_assert(kTimerPriorityWord == 0x418 && kTimerPriorityShift == 24);
static_assert(redistributorPriority(0x418, false) == 0x80808080);
static_assert(redistributorPriority(0x418, true) == 0x60808080);
constexpr bool otherWordsUnchanged() {
  for (unsigned offset = 0x400; offset < 0x420; offset += 4) {
    if (offset != 0x418 && redistributorPriority(offset, true) != 0x80808080)
      return false;
  }
  return true;
}
static_assert(otherWordsUnchanged());
""")
        subprocess.run(['c++', '-std=c++20', '-Wall', '-Wextra', '-Werror', '-fsyntax-only', fixture],
                       check=True)


    def test_concurrent_ipi_totals(self):
        increments = re.findall(r'__atomic_fetch_add \(&armcpu_ipi_\w+, 1, __ATOMIC_RELAXED\);',
                                self.text)
        self.assertEqual(sum('armcpu_ipi_sent' in line for line in increments), 1)
        self.assertEqual(sum('armcpu_ipi_interrupts' in line for line in increments), 2)
        fixture = self.root / 'ipi.cpp'
        fixture.write_text("""
#include <cassert>
#include <cstdint>
#include <thread>
volatile uint64_t armcpu_ipi_sent = 0, armcpu_ipi_interrupts = 0;
int main() {
  constexpr unsigned iterations = 50000;
  std::thread cores[8];
  for (auto &core : cores) {
    core = std::thread([] {
      for (unsigned i = 0; i < iterations; ++i) {
""" + '\n'.join(increments) + """
      }
    });
  }
  for (auto &core : cores) core.join();
  assert(armcpu_ipi_sent == 8 * iterations);
  assert(armcpu_ipi_interrupts == 16 * iterations);
}
""")
        binary = self.root / 'ipi'
        subprocess.run(['c++', '-std=c++20', '-Wall', '-Wextra', '-Werror', '-pthread',
                        fixture, '-o', binary], check=True)
        subprocess.run([binary], check=True)


    def test_timer_lateness_deadline_bins_and_snapshot(self):
        self.assertEqual(self.text.count('info.processor_idle = &ArmCpu::idleNotify;'), 2)
        self.assertIn('stats.pendingAtIdleExit = false;', self.text)
        self.assertIn('timerLateTicks (mach_absolute_time (), deadline)', self.text)
        self.assertIn('timerStats == 1 && armcpu_timer_deadline != nullptr', self.text)
        start = self.text.index('recordTimerInterrupt (gTimerStats[logicalId')
        self.assertLess(start, self.text.index('rtclock_intr (0);', start))
        policy = re.search(r'struct alignas \(128\) ArmCpuTimerStats .*?'
                           r'static void recordTimerInterrupt .*?^}', self.text,
                           re.DOTALL | re.MULTILINE).group()
        init = re.search(r'if \(timerStats == 1 && armcpu_timer_deadline != nullptr\) \{.*?^    \}',
                         self.text, re.DOTALL | re.MULTILINE).group()
        formatter = re.search(r'extern "C" size_t armcpu_timer_stats_format .*?^}', self.text,
                              re.DOTALL | re.MULTILINE).group()
        fixture = self.root / 'timer.cpp'
        fixture.write_text("""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#define ARMCPU_SMP_SLOTS 8
static uint64_t gTimerStatsHz = 0;
static uint64_t armcpu_ipi_sent = 40, armcpu_ipi_interrupts = 39;
static volatile uint64_t armcpu_irq_long_drains = 2;
static volatile uint32_t armcpu_irq_drain_most = 4294967295u, armcpu_irq_drain_id = 336;
static constexpr uint64_t NSEC_PER_SEC = 1000000000;
static uint64_t rate, current;
static uint64_t deadline() { return 70000; }
static uint64_t (*armcpu_timer_deadline)() = deadline;
static uint64_t mach_absolute_time() { return current; }
static void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *ticks) {
  assert(ns == NSEC_PER_SEC);
  *ticks = rate;
}
static void boot(unsigned timerStats) {
""" + init + """
}
""" + policy + '\n' + formatter + """
static_assert(timerLateTicks(500, 0) == 0);
static_assert(timerLateTicks(500, 501) == 0);
static_assert(timerLateTicks(500, 500) == 0);
static_assert(timerLateTicks(501, 500) == 1);
static_assert(timerLateTicks(0x100001000ULL, 500) == UINT32_MAX);
static_assert(timerLateBucket(959, 19200000) == 0);
static_assert(timerLateBucket(960, 19200000) == 1);
static_assert(timerLateBucket(3839, 19200000) == 1);
static_assert(timerLateBucket(3840, 19200000) == 2);
static_assert(timerLateBucket(19199, 19200000) == 2);
static_assert(timerLateBucket(19200, 19200000) == 3);
static_assert(timerLateBucket(960, 19200001) == 0);
int main() {
  char buffer[2048];
  assert(armcpu_timer_stats_format(buffer, sizeof buffer) == 0);
  rate = 24000000;
  boot(0);
  assert(gTimerStatsHz == 0);
  armcpu_timer_deadline = nullptr;
  boot(1);
  assert(gTimerStatsHz == 0);
  armcpu_timer_deadline = deadline;
  for (uint64_t hz : {24000000, 19200000}) {
    rate = hz;
    boot(1);
    assert(gTimerStatsHz == hz);
    gTimerStats[0] = {};
    for (unsigned us : {50, 200, 1000}) {
      current = deadline() + hz * us / 1000000 - 1;
      recordTimerInterrupt(gTimerStats[0], false);
      ++current;
      recordTimerInterrupt(gTimerStats[0], false);
    }
    armcpu_timer_stats_format(buffer, sizeof buffer);
    assert(strstr(buffer, "cpu0 awake 1/2/2/1 max_us=1000\\n"));
  }
  gTimerStats[0] = {};
  gTimerStats[7].count[1][3] = 5;
  gTimerStats[7].most[1] = 38400;
  assert(armcpu_timer_stats_format(nullptr, 0) == 0);
  const size_t used = armcpu_timer_stats_format(buffer, sizeof buffer);
  assert(used == strlen(buffer));
  assert(strstr(buffer, "hz=19200000 ipi_sent=40 ipi_taken=39\\n"));
  assert(strstr(buffer, "cpu0 awake 0/0/0/0 max_us=0\\n"));
  assert(strstr(buffer, "cpu7 idle 0/0/0/5 max_us=2000\\n"));
  assert(!strcmp(strstr(buffer, "drains "), "drains long=2 most=4294967295 id=336\\n"));   // last, so older readers keep theirs
  assert(armcpu_timer_stats_format(buffer, 1) == 0 && buffer[0] == '\\0');
  assert(armcpu_timer_stats_format(buffer, 4) == 3 && strcmp(buffer, "hz=") == 0);
}
""")
        binary = self.root / 'timer'
        subprocess.run(['c++', '-std=c++20', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all', fixture,
                        '-o', binary], check=True)
        subprocess.run([binary], check=True)
        patch = REPO / 'patches/k27/0103-k27-armcpu-timer-stats.patch'
        kernel_patch = patch.read_text()
        self.assertIn('SYSCTL_PROC(_machdep, OID_AUTO, armcpu_timer_stats,', kernel_patch)
        self.assertIn('return getCpuDatap()->rtcPop;', kernel_patch)


    def test_longest_drain_names_its_last_interrupt(self):
        """ArmCpu::interrupt itself, its three system register instructions replaced by a scripted controller."""
        body = re.search(r'^void ArmCpu::interrupt \(void\)\n.*?^}', self.text, re.DOTALL | re.MULTILINE).group()
        for instruction, double in (('__asm__ volatile ("mrs %0, icc_iar1_el1" : "=r" (id));', 'id = next ();'),
                                    ('__asm__ volatile ("msr icc_eoir1_el1, %0\\n\\tisb" :: "r" (id) : "memory");',
                                     'assert (id < 1020);')):
            self.assertEqual(body.count(instruction), 1)
            body = body.replace(instruction, double)
        record = re.findall(r'^volatile uint\d+_t armcpu_irq_(?:long_drains|drain_most|drain_id) = \d+;', self.text, re.MULTILINE)
        self.assertEqual(len(record), 3)
        fixture = self.root / 'drain.cpp'
        fixture.write_text("""
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <vector>
#define ARMCPU_SMP_SLOTS 8
#define panic(...) abort()
""" + '\n'.join(record) + """
static uint64_t gTimerStatsHz, armcpu_timer_interrupts, armcpu_ipi_interrupts, armcpu_spi_unhandled;
static uint32_t armcpu_irq_phase, armcpu_irq_id, armcpu_core_timer[8], armcpu_core_sgi[8], armcpu_spi_unhandled_id, gDist = 1;
static bool diagnosePower, gSpiIpi;
static constexpr uint32_t kIpiSpiBase = 1008;
static struct ArmCpuTimerStats { bool pendingAtIdleExit; } gTimerStats[8];
static void recordTimerInterrupt(ArmCpuTimerStats &, bool) {}
static void rtclock_intr(int) {}
static void (*ipi_handler)();
static void write32(uint32_t, uint32_t, uint32_t) {}
static std::vector<uint32_t> script;
static size_t at;
static uint64_t next() { return at < script.size() ? script[at++] : 1023; }
static bool spiDispatch(uint32_t) { return true; }
struct ArmCpu { unsigned logicalId = 0; void interrupt(); };
""" + body + """
static void drain(std::vector<uint32_t> ids) { script = ids; at = 0; ArmCpu().interrupt(); }
int main() {
  drain({});
  assert(armcpu_irq_drain_most == 0 && armcpu_irq_drain_id == 1023 && armcpu_irq_long_drains == 0);
  drain({27, 0, 332});
  assert(armcpu_irq_drain_most == 3 && armcpu_irq_drain_id == 332);
  drain({27, 0});                                    // shorter: the record stays
  drain({115, 115, 27});                             // as long: the first one stays
  assert(armcpu_irq_drain_most == 3 && armcpu_irq_drain_id == 332);
  std::vector<uint32_t> held(500, 336);
  held.insert(held.begin(), 27);
  drain(held);
  assert(armcpu_irq_drain_most == 501 && armcpu_irq_drain_id == 336 && armcpu_irq_long_drains == 1);
}
""")
        binary = self.root / 'drain'
        subprocess.run(['c++', '-std=c++20', '-Wall', '-Wextra', '-Werror', fixture, '-o', binary], check=True)
        subprocess.run([binary], check=True)


if __name__ == '__main__':
    unittest.main()
